#pragma once

// Native Vulkan 1.1+ Hardware GS Raster Backend (desktop Windows)
// Included solely from ps2_runtime.cpp (not a PCH header) for fast incremental builds.

#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)

#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_types.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "ps2_vk_host.h"
#include "shsm_prompt_atlas.h"
#include "vk_shaders_spv.h"

#include <vulkan/vulkan.h>
#ifndef VK_API_VERSION_1_1
#define VK_API_VERSION_1_1 VK_MAKE_VERSION(1, 1, 0)
#endif
#ifndef VK_API_VERSION_1_2
#define VK_API_VERSION_1_2 VK_MAKE_VERSION(1, 2, 0)
#endif
#ifndef VK_API_VERSION_1_3
#define VK_API_VERSION_1_3 VK_MAKE_VERSION(1, 3, 0)
#endif
#ifndef VK_VERSION_1_1
typedef VkResult (VKAPI_PTR *PFN_vkEnumerateInstanceVersion)(uint32_t* pApiVersion);
#endif
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
extern "C" void *glfwGetWin32Window(GLFWwindow *window);

#if defined(PS2X_ENABLE_DEBUG_UI)
#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_vulkan.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps2_vk
{
    struct ToastOverlay
    {
        bool active = false;
        std::string text;
        uint8_t r = 80;
        uint8_t g = 235;
        uint8_t b = 120;
        uint8_t a = 255;
    };

    struct VkGraphicsConfig
    {
        int internalScale = 3;      // legacy 1..4 fallback
        int internalResW = 0;       // 0 = PS2 Native (512x448), or exact commercial width (1366, 1920, 2560, 3840, ...)
        int internalResH = 0;       // 0 = PS2 Native (512x448), or exact commercial height (768, 1080, 1440, 2160, ...)
        bool vsync = true;          // true = FIFO, false = MAILBOX/IMMEDIATE
        int aspectMode = 0;         // 0 = 16:9, 1 = 4:3, 2 = Stretch, 3 = 21:9, 4 = 32:9
        int texFilterMode = 0;      // 0 = PS2 Native, 1 = Forced Bilinear, 2 = Nearest
        int anisoLevel = 4;         // 1, 4, 8, 16
        bool fxaa = false;          // Post-process FXAA
        float casSharpness = 0.65f; // 0.0 .. 1.0
        float gamma = 1.0f;         // 0.80 .. 1.30
        int staticFilterLevel = 10; // 0 .. 10 (10 = default game static, 0 = off)
        float contrast = 1.0f;      // 0.80 .. 1.30
        float saturation = 1.0f;    // 0.50 .. 1.50
        float colorTemp = 0.0f;     // -1.0 (icy cool) .. +1.0 (warm)
        int bloomLevel = 5;         // 0 .. 10 (5 = default PS2, <5 soften, >5 flashlight bloom)
        int shadowSoftness = 0;     // 0 = OFF, 1 = LOW, 2 = HIGH
    };

    struct VkPerfStats
    {
        std::string gpuName;
        int internalScale = 3;
        uint32_t dispW = 0u;
        uint32_t dispH = 0u;
        uint32_t swapW = 0u;
        uint32_t swapH = 0u;
        uint32_t batchesPerFrame = 0u;
        uint32_t vertsPerFrame = 0u;
        uint32_t renderTargetCount = 0u;
        uint32_t texCacheCount = 0u;
        uint32_t pipelineCount = 0u;
        double frameRenderMs = 0.0;
        float presentX = 0.0f;
        float presentY = 0.0f;
        float presentW = 1280.0f;
        float presentH = 720.0f;
    };

    // Fast PS2 VRAM swizzle tables for GPU texture decoding & shadow VRAM updates
    struct VramSwizzleTables
    {
        bool ready = false;
        GSMem::PixelStorageTraits<GSMem::C32>::PageLookupTableT c32{};
        GSMem::PixelStorageTraits<GSMem::C16>::PageLookupTableT c16{};
        GSMem::PixelStorageTraits<GSMem::C16S>::PageLookupTableT c16s{};
        GSMem::PixelStorageTraits<GSMem::P8>::PageLookupTableT p8{};
        GSMem::PixelStorageTraits<GSMem::P4>::PageLookupTableT p4{};

        void init()
        {
            if (ready)
                return;
            static constexpr GSMem::PixelStorageTraits<GSMem::C32>::BlockLookupTableT kBlockC32{{
                {0, 1, 4, 5, 16, 17, 20, 21},
                {2, 3, 6, 7, 18, 19, 22, 23},
                {8, 9, 12, 13, 24, 25, 28, 29},
                {10, 11, 14, 15, 26, 27, 30, 31}}};
            static constexpr GSMem::PixelStorageTraits<GSMem::C32>::ColumnLookupTableT kColC32{{
                { 0,  1,  4,  5,  8,  9, 12, 13},
                { 2,  3,  6,  7, 10, 11, 14, 15},
                {16, 17, 20, 21, 24, 25, 28, 29},
                {18, 19, 22, 23, 26, 27, 30, 31},
                {32, 33, 36, 37, 40, 41, 44, 45},
                {34, 35, 38, 39, 42, 43, 46, 47},
                {48, 49, 52, 53, 56, 57, 60, 61},
                {50, 51, 54, 55, 58, 59, 62, 63}}};
            static constexpr GSMem::PixelStorageTraits<GSMem::C16>::BlockLookupTableT kBlockC16{{
                {0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15},
                {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}}};
            static constexpr GSMem::PixelStorageTraits<GSMem::C16S>::BlockLookupTableT kBlockC16S{{
                {0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27},
                {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}}};
            static constexpr GSMem::PixelStorageTraits<GSMem::C16>::ColumnLookupTableT kColC16{{
                {  0,   2,   8,  10,  16,  18,  24,  26,   1,   3,   9,  11,  17,  19,  25,  27},
                {  4,   6,  12,  14,  20,  22,  28,  30,   5,   7,  13,  15,  21,  23,  29,  31},
                { 32,  34,  40,  42,  48,  50,  56,  58,  33,  35,  41,  43,  49,  51,  57,  59},
                { 36,  38,  44,  46,  52,  54,  60,  62,  37,  39,  45,  47,  53,  55,  61,  63},
                { 64,  66,  72,  74,  80,  82,  88,  90,  65,  67,  73,  75,  81,  83,  89,  91},
                { 68,  70,  76,  78,  84,  86,  92,  94,  69,  71,  77,  79,  85,  87,  93,  95},
                { 96,  98, 104, 106, 112, 114, 120, 122,  97,  99, 105, 107, 113, 115, 121, 123},
                {100, 102, 108, 110, 116, 118, 124, 126, 101, 103, 109, 111, 117, 119, 125, 127}}};
            static constexpr GSMem::PixelStorageTraits<GSMem::P8>::BlockLookupTableT kBlockP8{{
                {0, 1, 4, 5, 16, 17, 20, 21},
                {2, 3, 6, 7, 18, 19, 22, 23},
                {8, 9, 12, 13, 24, 25, 28, 29},
                {10, 11, 14, 15, 26, 27, 30, 31}}};
            static constexpr GSMem::PixelStorageTraits<GSMem::P8>::ColumnLookupTableT kColP8{{
                {  0,   4,  16,  20,  32,  36,  48,  52,   2,   6,  18,  22,  34,  38,  50,  54},
                {  8,  12,  24,  28,  40,  44,  56,  60,  10,  14,  26,  30,  42,  46,  58,  62},
                { 33,  37,  49,  53,   1,   5,  17,  21,  35,  39,  51,  55,   3,   7,  19,  23},
                { 41,  45,  57,  61,   9,  13,  25,  29,  43,  47,  59,  63,  11,  15,  27,  31},
                { 96, 100, 112, 116,  64,  68,  80,  84,  98, 102, 114, 118,  66,  70,  82,  86},
                {104, 108, 120, 124,  72,  76,  88,  92, 106, 110, 122, 126,  74,  78,  90,  94},
                { 65,  69,  81,  85,  97, 101, 113, 117,  67,  71,  83,  87,  99, 103, 115, 119},
                { 73,  77,  89,  93, 105, 109, 121, 125,  75,  79,  91,  95, 107, 111, 123, 127},
                {128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182},
                {136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190},
                {161, 165, 177, 181, 129, 133, 145, 149, 163, 167, 179, 183, 131, 135, 147, 151},
                {169, 173, 185, 189, 137, 141, 153, 157, 171, 175, 187, 191, 139, 143, 155, 159},
                {224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214},
                {232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222},
                {193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247},
                {201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255}}};
            static constexpr GSMem::PixelStorageTraits<GSMem::P4>::BlockLookupTableT kBlockP4{{
                {0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15},
                {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}}};
            static constexpr GSMem::PixelStorageTraits<GSMem::P4>::ColumnLookupTableT kColP4{{
                {  0,   8,  32,  40,  64,  72,  96, 104,   2,  10,  34,  42,  66,  74,  98, 106,   4,  12,  36,  44,  68,  76, 100, 108,   6,  14,  38,  46,  70,  78, 102, 110},
                { 16,  24,  48,  56,  80,  88, 112, 120,  18,  26,  50,  58,  82,  90, 114, 122,  20,  28,  52,  60,  84,  92, 116, 124,  22,  30,  54,  62,  86,  94, 118, 126},
                { 65,  73,  97, 105,   1,   9,  33,  41,  67,  75,  99, 107,   3,  11,  35,  43,  69,  77, 101, 109,   5,  13,  37,  45,  71,  79, 103, 111,   7,  15,  39,  47},
                { 81,  89, 113, 121,  17,  25,  49,  57,  83,  91, 115, 123,  19,  27,  51,  59,  85,  93, 117, 125,  21,  29,  53,  61,  87,  95, 119, 127,  23,  31,  55,  63},
                {192, 200, 224, 232, 128, 136, 160, 168, 194, 202, 226, 234, 130, 138, 162, 170, 196, 204, 228, 236, 132, 140, 164, 172, 198, 206, 230, 238, 134, 142, 166, 174},
                {208, 216, 240, 248, 144, 152, 176, 184, 210, 218, 242, 250, 146, 154, 178, 186, 212, 220, 244, 252, 148, 156, 180, 188, 214, 222, 246, 254, 150, 158, 182, 190},
                {129, 137, 161, 169, 193, 201, 225, 233, 131, 139, 163, 171, 195, 203, 227, 235, 133, 141, 165, 173, 197, 205, 229, 237, 135, 143, 167, 175, 199, 207, 231, 239},
                {145, 153, 177, 185, 209, 217, 241, 249, 147, 155, 179, 187, 211, 219, 243, 251, 149, 157, 181, 189, 213, 221, 245, 253, 151, 159, 183, 191, 215, 223, 247, 255},
                {256, 264, 288, 296, 320, 328, 352, 360, 258, 266, 290, 298, 322, 330, 354, 362, 260, 268, 292, 300, 324, 332, 356, 364, 262, 270, 294, 302, 326, 334, 358, 366},
                {272, 280, 304, 312, 336, 344, 368, 376, 274, 282, 306, 314, 338, 346, 370, 378, 276, 284, 308, 316, 340, 348, 372, 380, 278, 286, 310, 318, 342, 350, 374, 382},
                {321, 329, 353, 361, 257, 265, 289, 297, 323, 331, 355, 363, 259, 267, 291, 299, 325, 333, 357, 365, 261, 269, 293, 301, 327, 335, 359, 367, 263, 271, 295, 303},
                {337, 345, 369, 377, 273, 281, 305, 313, 339, 347, 371, 379, 275, 283, 307, 315, 341, 349, 373, 381, 277, 285, 309, 317, 343, 351, 375, 383, 279, 287, 311, 319},
                {448, 456, 480, 488, 384, 392, 416, 424, 450, 458, 482, 490, 386, 394, 418, 426, 452, 460, 484, 492, 388, 396, 420, 428, 454, 462, 486, 494, 390, 398, 422, 430},
                {464, 472, 496, 504, 400, 408, 432, 440, 466, 474, 498, 506, 402, 410, 434, 442, 468, 476, 500, 508, 404, 412, 436, 444, 470, 478, 502, 510, 406, 414, 438, 446},
                {385, 393, 417, 425, 449, 457, 481, 489, 387, 395, 419, 427, 451, 459, 483, 491, 389, 397, 421, 429, 453, 461, 485, 493, 391, 399, 423, 431, 455, 463, 487, 495},
                {401, 409, 433, 441, 465, 473, 497, 505, 403, 411, 435, 443, 467, 475, 499, 507, 405, 413, 437, 445, 469, 477, 501, 509, 407, 415, 439, 447, 471, 479, 503, 511}}};
            GSMem::PixelStorageTraits<GSMem::C32>::InitPageLookupTable(c32, kBlockC32, kColC32);
            GSMem::PixelStorageTraits<GSMem::C16>::InitPageLookupTable(c16, kBlockC16, kColC16);
            GSMem::PixelStorageTraits<GSMem::C16S>::InitPageLookupTable(c16s, kBlockC16S, kColC16);
            GSMem::PixelStorageTraits<GSMem::P8>::InitPageLookupTable(p8, kBlockP8, kColP8);
            GSMem::PixelStorageTraits<GSMem::P4>::InitPageLookupTable(p4, kBlockP4, kColP4);
            ready = true;
        }
    };

    inline bool isFourBitPsm(uint8_t psm)
    {
        return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    inline bool isEightBitPsm(uint8_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    }

    inline uint32_t swizzleClutCSM1(uint32_t idx)
    {
        if ((idx & 0x18u) == 0x08u) return idx + 8u;
        if ((idx & 0x18u) == 0x10u) return idx - 8u;
        return idx;
    }

    inline uint32_t rgba5551To8888(uint16_t c)
    {
        const uint32_t r = (c & 0x1Fu);
        const uint32_t g = ((c >> 5) & 0x1Fu);
        const uint32_t b = ((c >> 10) & 0x1Fu);
        const uint32_t a = (c & 0x8000u) ? 0x80u : 0x00u;
        return ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16) | (a << 24);
    }

    inline uint16_t rgba8888To5551(uint32_t c)
    {
        const uint16_t r = static_cast<uint16_t>((c >> 3) & 0x1Fu);
        const uint16_t g = static_cast<uint16_t>((c >> 11) & 0x1Fu);
        const uint16_t b = static_cast<uint16_t>((c >> 19) & 0x1Fu);
        const uint16_t a = ((c >> 24) >= 0x80u) ? 0x8000u : 0x0000u;
        return static_cast<uint16_t>(r | (g << 5) | (b << 10) | a);
    }

    inline uint32_t applyTexaVk(const GSTexaReg &texa, uint8_t psm, uint32_t rgba)
    {
        if (psm == GS_PSM_CT24)
        {
            const uint8_t a = (texa.aem && (rgba & 0x00FFFFFFu) == 0u) ? 0u : texa.ta0;
            return (rgba & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24u);
        }
        if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S)
        {
            const bool aBit = (rgba & 0xFF000000u) != 0u;
            const uint8_t a = aBit ? texa.ta1 : ((texa.aem && (rgba & 0x00FFFFFFu) == 0u) ? 0u : texa.ta0);
            return (rgba & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24u);
        }
        return rgba;
    }

    inline uint32_t readVramSwizzled(const VramSwizzleTables &t, const uint8_t *vram, uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y)
    {
        if (!vram)
            return 0u;
        bw = std::max<uint32_t>(bw, 1u);
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
            return GSMem::PixelStorageTraits<GSMem::C32>::Read(t.c32, vram, base, bw, x, y);
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            return GSMem::PixelStorageTraits<GSMem::C32>::Read(t.c32, vram, base, bw, x, y) & 0x00FFFFFFu;
        case GS_PSM_CT16:
        case GS_PSM_Z16:
            return GSMem::PixelStorageTraits<GSMem::C16>::Read(t.c16, vram, base, bw, x, y);
        case GS_PSM_CT16S:
        case GS_PSM_Z16S:
            return GSMem::PixelStorageTraits<GSMem::C16S>::Read(t.c16s, vram, base, bw, x, y);
        case GS_PSM_T8:
            return GSMem::PixelStorageTraits<GSMem::P8>::Read(t.p8, vram, base, bw, x, y);
        case GS_PSM_T4:
            return GSMem::PixelStorageTraits<GSMem::P4>::Read(t.p4, vram, base, bw, x, y);
        case GS_PSM_T8H:
            return (GSMem::PixelStorageTraits<GSMem::C32>::Read(t.c32, vram, base, bw, x, y) >> 24u) & 0xFFu;
        case GS_PSM_T4HL:
            return (GSMem::PixelStorageTraits<GSMem::C32>::Read(t.c32, vram, base, bw, x, y) >> 24u) & 0x0Fu;
        case GS_PSM_T4HH:
            return (GSMem::PixelStorageTraits<GSMem::C32>::Read(t.c32, vram, base, bw, x, y) >> 28u) & 0x0Fu;
        default:
            return GSMem::PixelStorageTraits<GSMem::C32>::Read(t.c32, vram, base, bw, x, y);
        }
    }

    inline void writeVramSwizzled(const VramSwizzleTables &t, uint8_t *vram, uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
    {
        if (!vram)
            return;
        bw = std::max<uint32_t>(bw, 1u);
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
            GSMem::PixelStorageTraits<GSMem::C32>::Write(t.c32, vram, base, bw, x, y, value);
            break;
        case GS_PSM_CT24:
        case GS_PSM_Z24:
        {
            const uint32_t old = GSMem::PixelStorageTraits<GSMem::C32>::Read(t.c32, vram, base, bw, x, y);
            GSMem::PixelStorageTraits<GSMem::C32>::Write(t.c32, vram, base, bw, x, y, (old & 0xFF000000u) | (value & 0x00FFFFFFu));
            break;
        }
        case GS_PSM_CT16:
        case GS_PSM_Z16:
            GSMem::PixelStorageTraits<GSMem::C16>::Write(t.c16, vram, base, bw, x, y, static_cast<uint16_t>(value));
            break;
        case GS_PSM_CT16S:
        case GS_PSM_Z16S:
            GSMem::PixelStorageTraits<GSMem::C16S>::Write(t.c16s, vram, base, bw, x, y, static_cast<uint16_t>(value));
            break;
        case GS_PSM_T8:
            GSMem::PixelStorageTraits<GSMem::P8>::Write(t.p8, vram, base, bw, x, y, static_cast<uint8_t>(value));
            break;
        case GS_PSM_T4:
            GSMem::PixelStorageTraits<GSMem::P4>::Write(t.p4, vram, base, bw, x, y, static_cast<uint8_t>(value & 0x0Fu));
            break;
        case GS_PSM_T8H:
        {
            const uint32_t old = GSMem::PixelStorageTraits<GSMem::C32>::Read(t.c32, vram, base, bw, x, y);
            GSMem::PixelStorageTraits<GSMem::C32>::Write(t.c32, vram, base, bw, x, y, (old & 0x00FFFFFFu) | ((value & 0xFFu) << 24u));
            break;
        }
        case GS_PSM_T4HL:
        {
            const uint32_t old = GSMem::PixelStorageTraits<GSMem::C32>::Read(t.c32, vram, base, bw, x, y);
            GSMem::PixelStorageTraits<GSMem::C32>::Write(t.c32, vram, base, bw, x, y, (old & 0xF0FFFFFFu) | ((value & 0x0Fu) << 24u));
            break;
        }
        case GS_PSM_T4HH:
        {
            const uint32_t old = GSMem::PixelStorageTraits<GSMem::C32>::Read(t.c32, vram, base, bw, x, y);
            GSMem::PixelStorageTraits<GSMem::C32>::Write(t.c32, vram, base, bw, x, y, (old & 0x0FFFFFFFu) | ((value & 0x0Fu) << 28u));
            break;
        }
        default:
            break;
        }
    }

    inline uint64_t hashBytes64(const uint8_t *data, size_t size)
    {
        uint64_t h = 0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(size) * 0xBF58476D1CE4E5B9ull);
        size_t i = 0;
        for (; i + 8u <= size; i += 8u)
        {
            uint64_t w = 0u;
            std::memcpy(&w, data + i, 8u);
            h ^= w;
            h *= 0x9E3779B185EBCA87ull;
            h ^= (h >> 31u);
        }
        for (; i < size; ++i)
        {
            h ^= data[i];
            h *= 0x100000001B3ull;
        }
        return h ? h : 1ull;
    }

    inline void computePageBounds(uint32_t baseBlock, uint32_t bw, uint8_t psm, uint32_t height, uint32_t &outStartPage, uint32_t &outEndPage)
    {
        bw = std::max<uint32_t>(bw, 1u);
        uint32_t pageW = 64u, pageH = 32u;
        if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_Z16 || psm == GS_PSM_Z16S)
        {
            pageW = 64u;
            pageH = 64u;
        }
        else if (psm == GS_PSM_T8)
        {
            pageW = 128u;
            pageH = 64u;
        }
        else if (psm == GS_PSM_T4)
        {
            pageW = 128u;
            pageH = 128u;
        }
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, (bw * 64u + pageW - 1u) / pageW);
        const uint32_t pageRows = std::max<uint32_t>(1u, (height + pageH - 1u) / pageH);
        const uint32_t totalPages = pagesPerRow * pageRows;
        outStartPage = (baseBlock / 32u) & 511u;
        outEndPage = std::min<uint32_t>(511u, outStartPage + totalPages - 1u);
    }

    inline void computeUploadPageBounds(uint32_t baseBlock, uint32_t bw, uint8_t psm, uint32_t dsay, uint32_t rrh, uint32_t &outStartPage, uint32_t &outEndPage)
    {
        bw = std::max<uint32_t>(bw, 1u);
        uint32_t pageW = 64u, pageH = 32u;
        if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_Z16 || psm == GS_PSM_Z16S)
        {
            pageW = 64u;
            pageH = 64u;
        }
        else if (psm == GS_PSM_T8)
        {
            pageW = 128u;
            pageH = 64u;
        }
        else if (psm == GS_PSM_T4)
        {
            pageW = 128u;
            pageH = 128u;
        }
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, (bw * 64u + pageW - 1u) / pageW);
        const uint32_t effH = std::max<uint32_t>(1u, rrh);
        const uint32_t firstRow = dsay / pageH;
        const uint32_t lastRow = (dsay + effH - 1u) / pageH;
        const uint32_t basePage = (baseBlock / 32u) & 511u;
        outStartPage = std::min<uint32_t>(511u, basePage + firstRow * pagesPerRow);
        outEndPage = std::min<uint32_t>(511u, basePage + (lastRow + 1u) * pagesPerRow - 1u);
    }

    inline uint32_t computeSinglePageBlockMask(const VramSwizzleTables &tables, uint32_t dbp, uint8_t dpsm,
                                               uint32_t dsax, uint32_t dsay, uint32_t rrw, uint32_t rrh,
                                               uint32_t &ioStartPage, uint32_t &ioEndPage)
    {
        if (ioStartPage != ioEndPage || rrw == 0u || rrh == 0u)
            return 0xFFFFFFFFu;
        uint32_t stepX = 8u, stepY = 8u;
        if (dpsm == GS_PSM_CT16 || dpsm == GS_PSM_CT16S || dpsm == GS_PSM_Z16 || dpsm == GS_PSM_Z16S)
        {
            stepX = 16u;
            stepY = 8u;
        }
        else if (dpsm == GS_PSM_T8)
        {
            stepX = 16u;
            stepY = 16u;
        }
        else if (dpsm == GS_PSM_T4)
        {
            stepX = 32u;
            stepY = 16u;
        }
        else if (dpsm != GS_PSM_CT32 && dpsm != GS_PSM_CT24 && dpsm != GS_PSM_Z32 && dpsm != GS_PSM_Z24)
        {
            return 0xFFFFFFFFu;
        }
        static constexpr uint8_t kBlk32P8[4][8] = {
            {0, 1, 4, 5, 16, 17, 20, 21},
            {2, 3, 6, 7, 18, 19, 22, 23},
            {8, 9, 12, 13, 24, 25, 28, 29},
            {10, 11, 14, 15, 26, 27, 30, 31}};
        static constexpr uint8_t kBlk16P4[8][4] = {
            {0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15},
            {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
        static constexpr uint8_t kBlk16S[8][4] = {
            {0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27},
            {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}};
        (void)tables;
        const uint32_t baseOff = dbp & 31u;
        const uint32_t x0 = dsax & ~(stepX - 1u);
        const uint32_t y0 = dsay & ~(stepY - 1u);
        const uint32_t x1 = dsax + rrw;
        const uint32_t y1 = dsay + rrh;
        uint32_t mask = 0u;
        for (uint32_t y = y0; y < y1; y += stepY)
        {
            for (uint32_t x = x0; x < x1; x += stepX)
            {
                uint32_t blkOff = 0u;
                if (dpsm == GS_PSM_CT32 || dpsm == GS_PSM_CT24 || dpsm == GS_PSM_Z32 || dpsm == GS_PSM_Z24)
                    blkOff = kBlk32P8[(y >> 3u) & 3u][(x >> 3u) & 7u];
                else if (dpsm == GS_PSM_CT16 || dpsm == GS_PSM_Z16)
                    blkOff = kBlk16P4[(y >> 3u) & 7u][(x >> 4u) & 3u];
                else if (dpsm == GS_PSM_CT16S || dpsm == GS_PSM_Z16S)
                    blkOff = kBlk16S[(y >> 3u) & 7u][(x >> 4u) & 3u];
                else if (dpsm == GS_PSM_T8)
                    blkOff = kBlk32P8[(y >> 4u) & 3u][(x >> 4u) & 7u];
                else
                    blkOff = kBlk16P4[(y >> 4u) & 7u][(x >> 5u) & 3u];
                const uint32_t b = baseOff + blkOff;
                if (b >= 32u)
                {
                    ioEndPage = std::min<uint32_t>(511u, ioStartPage + 1u);
                    return 0xFFFFFFFFu;
                }
                mask |= (1u << b);
            }
        }
        return mask ? mask : 0xFFFFFFFFu;
    }

    inline bool uploadRegionsOverlap(uint32_t aSp, uint32_t aEp, uint32_t aMask,
                                     uint32_t bSp, uint32_t bEp, uint32_t bMask)
    {
        if (aEp < bSp || aSp > bEp)
            return false;
        if (aSp == aEp && bSp == bEp)
            return (aMask & bMask) != 0u;
        return true;
    }

    class GSVkBackend final : public GSRasterBackend
    {
    public:
        explicit GSVkBackend(int internalScale = 3)
            : m_scale(std::clamp(internalScale, 1, 4))
            , m_scaleX(static_cast<double>(std::clamp(internalScale, 1, 4)))
            , m_scaleY(static_cast<double>(std::clamp(internalScale, 1, 4)))
        {
            m_tables.init();
        }

        ~GSVkBackend() override
        {
            shutdownVk();
        }

        bool initVk(GLFWwindow *window)
        {
            if (m_vkReady)
                return true;
            if (!window)
                return false;
            m_window = window;

            if (!createInstance())
                return false;
            if (glfwCreateWindowSurface(m_instance, m_window, nullptr, &m_surface) != VK_SUCCESS)
            {
                std::fprintf(stderr, "[GS:VK] surface creation failed\n");
                shutdownVk();
                return false;
            }
            if (!selectPhysicalDeviceAndQueue() || !createDevice())
            {
                shutdownVk();
                return false;
            }
            if (!createRenderPasses() || !createDescriptorLayoutsAndSamplers() ||
                !createShaderModulesAndLayouts() || !createFixedPipelines() ||
                !createFrameSyncAndBuffers() || !createStaticTextures())
            {
                shutdownVk();
                return false;
            }
            if (!createSwapchainResources())
            {
                shutdownVk();
                return false;
            }
#if defined(PS2X_ENABLE_DEBUG_UI)
            if (!initImGuiVulkan())
            {
                shutdownVk();
                return false;
            }
#endif

            m_vkReady = true;
            std::printf("[GS:VK] Initialized Vulkan Hardware Backend: %s | Scale=%dx\n",
                        m_gpuName.c_str(), m_scale);
            std::fflush(stdout);
            return true;
        }

        void shutdownVk()
        {
            m_shuttingDown.store(true, std::memory_order_release);
            m_queueCv.notify_all();
            if (m_device != VK_NULL_HANDLE)
                vkDeviceWaitIdle(m_device);

#if defined(PS2X_ENABLE_DEBUG_UI)
            if (m_imguiReady)
            {
                ImGui_ImplVulkan_Shutdown();
                ImGui_ImplGlfw_Shutdown();
                ImGui::DestroyContext();
                m_imguiReady = false;
            }
            if (m_imguiDescPool != VK_NULL_HANDLE)
            {
                vkDestroyDescriptorPool(m_device, m_imguiDescPool, nullptr);
                m_imguiDescPool = VK_NULL_HANDLE;
            }
#endif

            if (m_device != VK_NULL_HANDLE)
            {
                destroyCachedTexturesAndTargets();
                destroyGpuTex(m_scratchTex);
                destroyGpuTex(m_subRtTex);
                destroyGpuTex(m_stagingTex);
                destroyGpuTex(m_readbackTex);
                destroyGpuTex(m_whiteTex);
                destroyGpuTex(m_clutTex);

                for (uint32_t fi = 0; fi < kMaxFramesInFlight; ++fi)
                {
                    flushTrash(fi);
                    destroyBuffer(m_vboRings[fi]);
                    destroyBuffer(m_stagingRings[fi]);
                    for (VkDescriptorPool p : m_overflowPools[fi])
                        vkDestroyDescriptorPool(m_device, p, nullptr);
                    m_overflowPools[fi].clear();
                    if (m_descPools[fi] != VK_NULL_HANDLE)
                        vkDestroyDescriptorPool(m_device, m_descPools[fi], nullptr);
                    if (m_cmdPools[fi] != VK_NULL_HANDLE)
                        vkDestroyCommandPool(m_device, m_cmdPools[fi], nullptr);
                    if (m_imageAvailSems[fi] != VK_NULL_HANDLE)
                        vkDestroySemaphore(m_device, m_imageAvailSems[fi], nullptr);
                    if (m_inFlightFences[fi] != VK_NULL_HANDLE)
                        vkDestroyFence(m_device, m_inFlightFences[fi], nullptr);
                    m_descPools[fi] = VK_NULL_HANDLE;
                    m_cmdPools[fi] = VK_NULL_HANDLE;
                    m_imageAvailSems[fi] = VK_NULL_HANDLE;
                    m_inFlightFences[fi] = VK_NULL_HANDLE;
                }
                destroyFreeTexPoolAndSlabs();
                destroyBuffer(m_readbackBuf);

                destroySwapchainResources();

                for (auto &kv : m_mainPipelines)
                {
                    if (kv.second != VK_NULL_HANDLE)
                        vkDestroyPipeline(m_device, kv.second, nullptr);
                }
                m_mainPipelines.clear();
                if (m_pipeGtoA != VK_NULL_HANDLE) vkDestroyPipeline(m_device, m_pipeGtoA, nullptr);
                if (m_pipeClutL2l != VK_NULL_HANDLE) vkDestroyPipeline(m_device, m_pipeClutL2l, nullptr);
                if (m_pipePresentCas != VK_NULL_HANDLE) vkDestroyPipeline(m_device, m_pipePresentCas, nullptr);
                m_pipeGtoA = m_pipeClutL2l = m_pipePresentCas = VK_NULL_HANDLE;

                if (m_pipeCache != VK_NULL_HANDLE) vkDestroyPipelineCache(m_device, m_pipeCache, nullptr);
                m_pipeCache = VK_NULL_HANDLE;

                if (m_pipeLayoutMain != VK_NULL_HANDLE) vkDestroyPipelineLayout(m_device, m_pipeLayoutMain, nullptr);
                if (m_pipeLayoutPresent != VK_NULL_HANDLE) vkDestroyPipelineLayout(m_device, m_pipeLayoutPresent, nullptr);
                m_pipeLayoutMain = m_pipeLayoutPresent = VK_NULL_HANDLE;

                if (m_modMainVert != VK_NULL_HANDLE) vkDestroyShaderModule(m_device, m_modMainVert, nullptr);
                if (m_modMainFrag != VK_NULL_HANDLE) vkDestroyShaderModule(m_device, m_modMainFrag, nullptr);
                if (m_modGtoAFrag != VK_NULL_HANDLE) vkDestroyShaderModule(m_device, m_modGtoAFrag, nullptr);
                if (m_modClutL2lFrag != VK_NULL_HANDLE) vkDestroyShaderModule(m_device, m_modClutL2lFrag, nullptr);
                if (m_modPresentVert != VK_NULL_HANDLE) vkDestroyShaderModule(m_device, m_modPresentVert, nullptr);
                if (m_modPresentFrag != VK_NULL_HANDLE) vkDestroyShaderModule(m_device, m_modPresentFrag, nullptr);
                m_modMainVert = m_modMainFrag = m_modGtoAFrag = m_modClutL2lFrag = m_modPresentVert = m_modPresentFrag = VK_NULL_HANDLE;

                for (int l = 0; l < 2; ++l)
                    for (int u = 0; u < 2; ++u)
                        for (int v = 0; v < 2; ++v)
                            if (m_samplers[l][u][v] != VK_NULL_HANDLE)
                            {
                                vkDestroySampler(m_device, m_samplers[l][u][v], nullptr);
                                m_samplers[l][u][v] = VK_NULL_HANDLE;
                            }
                for (int a = 0; a < 4; ++a)
                    for (int u = 0; u < 2; ++u)
                        for (int v = 0; v < 2; ++v)
                            if (m_anisoSamplers[a][u][v] != VK_NULL_HANDLE)
                            {
                                vkDestroySampler(m_device, m_anisoSamplers[a][u][v], nullptr);
                                m_anisoSamplers[a][u][v] = VK_NULL_HANDLE;
                            }

                if (m_dsLayout2Tex != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(m_device, m_dsLayout2Tex, nullptr);
                m_dsLayout2Tex = VK_NULL_HANDLE;

                if (m_rpColorDepth != VK_NULL_HANDLE) vkDestroyRenderPass(m_device, m_rpColorDepth, nullptr);
                if (m_rpColorOnly != VK_NULL_HANDLE) vkDestroyRenderPass(m_device, m_rpColorOnly, nullptr);
                if (m_rpSwapchain != VK_NULL_HANDLE) vkDestroyRenderPass(m_device, m_rpSwapchain, nullptr);
                m_rpColorDepth = m_rpColorOnly = m_rpSwapchain = VK_NULL_HANDLE;

                vkDestroyDevice(m_device, nullptr);
                m_device = VK_NULL_HANDLE;
            }

            if (m_surface != VK_NULL_HANDLE && m_instance != VK_NULL_HANDLE)
            {
                vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
                m_surface = VK_NULL_HANDLE;
            }
            if (m_instance != VK_NULL_HANDLE)
            {
                vkDestroyInstance(m_instance, nullptr);
                m_instance = VK_NULL_HANDLE;
            }
            m_vkReady = false;
        }

        int internalScale() const { return m_scale; }

        const VkGraphicsConfig &graphicsConfig() const { return m_gfxConfig; }

        void recomputeTargetScale(const VkGraphicsConfig &cfg, double &outScaleX, double &outScaleY) const
        {
            outScaleX = (cfg.internalResW > 0 && cfg.internalResH > 0)
                            ? std::clamp(static_cast<double>(cfg.internalResW) / 512.0, 1.0, 8.0)
                            : static_cast<double>(cfg.internalScale);
            outScaleY = (cfg.internalResW > 0 && cfg.internalResH > 0)
                            ? std::clamp(static_cast<double>(cfg.internalResH) / 448.0, 1.0, 8.0)
                            : static_cast<double>(cfg.internalScale);
        }

        void applyGraphicsConfig(const VkGraphicsConfig &cfg)
        {
            VkGraphicsConfig next = cfg;
            next.internalScale = std::clamp(next.internalScale, 1, 4);
            if (next.internalResW > 0 && next.internalResH > 0)
            {
                next.internalResW = std::clamp(next.internalResW, 512, 4096);
                next.internalResH = std::clamp(next.internalResH, 448, 2560);
            }
            else
            {
                next.internalResW = 0;
                next.internalResH = 0;
            }
            next.aspectMode = std::clamp(next.aspectMode, 0, 4);
            next.texFilterMode = std::clamp(next.texFilterMode, 0, 2);
            if (next.anisoLevel != 1 && next.anisoLevel != 4 && next.anisoLevel != 8 && next.anisoLevel != 16)
                next.anisoLevel = 4;
            next.casSharpness = std::clamp(next.casSharpness, 0.0f, 1.0f);
            next.gamma = std::clamp(next.gamma, 0.70f, 1.40f);
            next.staticFilterLevel = std::clamp(next.staticFilterLevel, 0, 10);
            next.contrast = std::clamp(next.contrast, 0.80f, 1.30f);
            next.saturation = std::clamp(next.saturation, 0.50f, 1.50f);
            next.colorTemp = std::clamp(next.colorTemp, -1.0f, 1.0f);
            next.bloomLevel = std::clamp(next.bloomLevel, 0, 10);
            next.shadowSoftness = std::clamp(next.shadowSoftness, 0, 2);

            double nextScaleX = 1.0, nextScaleY = 1.0;
            recomputeTargetScale(next, nextScaleX, nextScaleY);

            const bool scaleChanged = (std::fabs(nextScaleX - m_scaleX) > 1e-5) ||
                                      (std::fabs(nextScaleY - m_scaleY) > 1e-5) ||
                                      (next.internalScale != m_scale);
            const bool vsyncChanged = (next.vsync != m_gfxConfig.vsync);
            m_gfxConfig = next;

            if (!m_vkReady)
            {
                m_scale = next.internalScale;
                m_scaleX = nextScaleX;
                m_scaleY = nextScaleY;
                return;
            }

            if (scaleChanged)
            {
                vkDeviceWaitIdle(m_device);
                destroyScaledTargetsOnly();
                for (uint32_t fi = 0; fi < kMaxFramesInFlight; ++fi)
                    flushTrash(fi);
                m_scale = next.internalScale;
                m_scaleX = nextScaleX;
                m_scaleY = nextScaleY;
                m_vkPageRtOwner.fill(UINT32_MAX);
                m_vkPageRtSeq.fill(0u);
                m_scratchValid = false;
                m_scratchAlphaValid = false;
                m_hasCachedDisplayRt = false;
            }

            if (vsyncChanged)
            {
                recreateSwapchain();
            }
        }

#if defined(PS2X_ENABLE_DEBUG_UI)
        ImFont *getUiFont() const { return m_uiFont; }
#endif

        VkPerfStats getPerfStats() const
        {
            VkPerfStats s{};
            s.gpuName = m_gpuName;
            s.internalScale = m_scale;
            s.dispW = m_cachedDisplayW;
            s.dispH = m_cachedDisplayH;
            s.swapW = m_swapExtent.width;
            s.swapH = m_swapExtent.height;
            s.batchesPerFrame = m_lastFrameBatches;
            s.vertsPerFrame = m_lastFrameVerts;
            s.renderTargetCount = static_cast<uint32_t>(m_renderTargets.size());
            s.texCacheCount = static_cast<uint32_t>(m_texCache.size() + m_texByHash.size());
            s.pipelineCount = static_cast<uint32_t>(m_mainPipelines.size());
            s.frameRenderMs = m_lastFrameRenderMs;
            s.presentX = m_lastPresentX;
            s.presentY = m_lastPresentY;
            s.presentW = m_lastPresentW;
            s.presentH = m_lastPresentH;
            return s;
        }

        // =========================================================================
        // GSRasterBackend interface (called primarily from gameThread)
        // =========================================================================

        void Initialize(uint8_t *vram, uint32_t vramSize) override
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_vram = vram;
            m_vramSize = vramSize;
            m_vkVram.assign(vramSize, 0u);
            if (vram && vramSize)
                std::memcpy(m_vkVram.data(), vram, vramSize);
            m_vkPageRtOwner.fill(UINT32_MAX);
            m_vkPageRtSeq.fill(0u);
            m_clut.fill(0u);
            m_clutCbp.fill(0u);
            m_clutGen = 1u;
            m_completedFrames.clear();
            m_prodCmds.clear();
            m_prodVertArena.clear();
            m_prodUploadArena.clear();
            m_prodPalArena.clear();
            m_seenDisplayFlip = false;
            m_hasLatchedFlipRegs = false;
            m_lastPalCacheKey = {};
            m_lastPalOffset = UINT32_MAX;
            m_transfer = {};
            m_transferState = {};
            m_transferState.direction = 3u;
            m_pendingUploadBytes.clear();
            m_vkPageGen.fill(1u);
            m_vkPageUploadSeq.fill(0u);
            m_vkDirectUploadSeq.fill(0u);
            m_hasLastRealFrameTp = false;
            m_gameFrameTimeHead = 0u;
            m_gameFrameTimeCount = 0u;
            m_lastQueuedDispfb1 = UINT64_MAX;
        }

        void Reset() override
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (m_vram && m_vramSize)
                std::memset(m_vram, 0, m_vramSize);
            m_clut.fill(0u);
            m_clutCbp.fill(0u);
            ++m_clutGen;
            m_lastPalOffset = UINT32_MAX;
            m_transfer = {};
            m_transferState = {};
            m_transferState.direction = 3u;
            m_pendingUploadBytes.clear();
            m_prodCmds.clear();
            m_prodVertArena.clear();
            m_prodUploadArena.clear();
            m_prodPalArena.clear();
            CompletedFrame rf{};
            Cmd cmd{};
            cmd.type = CmdType::Reset;
            rf.cmds.push_back(cmd);
            m_completedFrames.push_back(std::move(rf));
        }

        void Submit(const GSPrimitiveBatch &batch) override
        {
            if (batch.vertexCount == 0u || !m_vram)
                return;
            SubmitVertices(batch.state, batch.vertices.data(), batch.vertexCount);
        }

        void SubmitVertices(const GSDrawState &state, const GSVertex *verts, uint32_t vCnt) override
        {
            if (vCnt == 0u || !verts || !m_vram)
                return;

            uint32_t palOffset = UINT32_MAX;
            uint64_t palHash = 0u;
            const auto &tex0 = state.context.tex0;
            if (state.prim.tme && (isFourBitPsm(tex0.psm) || isEightBitPsm(tex0.psm)))
            {
                PalCacheKey key{m_clutGen, tex0.psm, tex0.cpsm, tex0.csm, tex0.csa,
                                state.texa.ta0, state.texa.ta1, static_cast<uint8_t>(state.texa.aem ? 1u : 0u)};
                if (m_lastPalOffset != UINT32_MAX && std::memcmp(&key, &m_lastPalCacheKey, sizeof(key)) == 0)
                {
                    palOffset = m_lastPalOffset;
                    palHash = m_lastPalHash;
                }
                else
                {
                    const uint32_t count = isEightBitPsm(tex0.psm) ? 256u : 16u;
                    palOffset = static_cast<uint32_t>(m_prodPalArena.size());
                    m_prodPalArena.resize(palOffset + count);
                    uint64_t h = 14695981039346656037ull;
                    for (uint32_t i = 0; i < count; ++i)
                    {
                        const uint32_t c = lookupClutCpu(state, static_cast<uint8_t>(i), tex0.cpsm, tex0.csm, tex0.csa, tex0.psm);
                        m_prodPalArena[palOffset + i] = c;
                        h ^= c;
                        h *= 1099511628211ull;
                    }
                    palHash = h;
                    m_lastPalCacheKey = key;
                    m_lastPalOffset = palOffset;
                    m_lastPalHash = palHash;
                }
            }

            const auto &ctx = state.context;
            const bool isSelfOverlap = (state.prim.tme && ctx.tex0.tbp0 == ctx.frame.fbp * 32u);
            if (!isSelfOverlap && !m_prodCmds.empty())
            {
                Cmd &prev = m_prodCmds.back();
                if (prev.type == CmdType::Draw &&
                    prev.palHash == palHash &&
                    prev.vertCount + vCnt <= 45000u &&
                    std::memcmp(&prev.drawState, &state, sizeof(GSDrawState)) == 0)
                {
                    m_prodVertArena.insert(m_prodVertArena.end(), verts, verts + vCnt);
                    prev.vertCount += vCnt;
                    return;
                }
            }

            const uint32_t vOff = static_cast<uint32_t>(m_prodVertArena.size());
            m_prodVertArena.insert(m_prodVertArena.end(), verts, verts + vCnt);

            Cmd cmd{};
            cmd.type = CmdType::Draw;
            cmd.drawState = state;
            cmd.vertOffset = vOff;
            cmd.vertCount = vCnt;
            cmd.palOffset = palOffset;
            cmd.palHash = palHash;
            m_prodCmds.push_back(cmd);
        }

        void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override
        {
            if (!m_vram || (!isFourBitPsm(tex0.psm) && !isEightBitPsm(tex0.psm)))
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

            ++m_clutGen;
            m_lastPalOffset = UINT32_MAX;
            const bool fourBit = isFourBitPsm(tex0.psm);
            const bool sixteenBit = (tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S);
            const bool thirtyTwoBit = (tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24);
            if (!sixteenBit && !thirtyTwoBit)
                return;

            const uint32_t entryCount = fourBit ? 16u : 256u;
            const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
            const uint32_t dstBase = (static_cast<uint32_t>(tex0.csa) & csaMask) << 4u;
            const bool loadCsm1Suffix = (tex0.csm == 0u && thirtyTwoBit && !fourBit);
            const uint32_t firstEntry = loadCsm1Suffix ? dstBase : 0u;

            for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
            {
                uint32_t sx = 0u, sy = 0u, sw = 1u;
                if (tex0.csm == 0u)
                {
                    const uint32_t srcIdx = swizzleClutCSM1(entry);
                    sx = srcIdx & 0x0Fu;
                    sy = srcIdx >> 4u;
                }
                else
                {
                    sw = texclut.cbw ? static_cast<uint32_t>(texclut.cbw) : 1u;
                    sx = (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
                    sy = static_cast<uint32_t>(texclut.cov);
                }
                const uint32_t raw = readVramSwizzled(m_tables, m_vram, tex0.cpsm, tex0.cbp, sw, sx, sy);
                const uint32_t dst = (loadCsm1Suffix ? entry : dstBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
                if (sixteenBit)
                {
                    m_clut[dst] = static_cast<uint16_t>(raw);
                }
                else
                {
                    m_clut[dst] = static_cast<uint16_t>(raw & 0xFFFFu);
                    m_clut[dst + 256u] = static_cast<uint16_t>(raw >> 16u);
                }
            }
        }

        void BeginTransfer(const GSTransferCommand &command) override
        {
            flushPendingUploadToProd();
            m_transfer = command;
            m_transferState.x = command.trxpos.dsax;
            m_transferState.y = command.trxpos.dsay;
            m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
            m_transferState.copiedPixels = 0u;
            m_transferState.direction = command.direction;
            m_transferState.localToHostPendingBytes = 0u;
            m_pendingUploadBytes.clear();

            if (command.direction == 2u)
            {
                if (m_transferState.totalPixels <= 2048u)
                    applyLocalToLocalOnBuffer(m_vram, command);
                Cmd cmd{};
                cmd.type = CmdType::LocalToLocal;
                cmd.transfer = command;
                m_prodCmds.push_back(cmd);
                m_transferState.copiedPixels = m_transferState.totalPixels;
                m_transferState.direction = 3u;
            }
            else if (command.direction == 1u)
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                performLocalToHostLocked();
            }
        }

        void UploadImage(const uint8_t *data, uint32_t sizeBytes) override
        {
            if (!data || sizeBytes == 0u || !m_vram || m_transferState.direction != 0u)
                return;
            if (m_transfer.trxreg.rrw == 0u || m_transfer.trxreg.rrh == 0u || m_transferState.totalPixels == 0u)
                return;

            const size_t prevSize = m_pendingUploadBytes.size();
            m_pendingUploadBytes.resize(prevSize + sizeBytes);
            std::memcpy(m_pendingUploadBytes.data() + prevSize, data, sizeBytes);

            if (m_transferState.totalPixels <= 2048u)
            {
                applyUploadChunkOnBuffer(m_vram, m_transfer, m_transferState, data, sizeBytes);
            }
            else
            {
                const uint32_t remaining = m_transferState.totalPixels - m_transferState.copiedPixels;
                uint32_t pxCount = 0u;
                const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
                if (dpsm == GS_PSM_CT32 || dpsm == GS_PSM_Z32) pxCount = sizeBytes / 4u;
                else if (dpsm == GS_PSM_CT24 || dpsm == GS_PSM_Z24) pxCount = sizeBytes / 3u;
                else if (dpsm == GS_PSM_CT16 || dpsm == GS_PSM_CT16S || dpsm == GS_PSM_Z16 || dpsm == GS_PSM_Z16S) pxCount = sizeBytes / 2u;
                else if (dpsm == GS_PSM_T8 || dpsm == GS_PSM_T8H) pxCount = sizeBytes;
                else if (dpsm == GS_PSM_T4 || dpsm == GS_PSM_T4HL || dpsm == GS_PSM_T4HH) pxCount = sizeBytes * 2u;
                else pxCount = sizeBytes / 4u;
                const uint32_t advance = std::min<uint32_t>(pxCount, remaining);
                m_transferState.copiedPixels += advance;
                if (m_transferState.copiedPixels >= m_transferState.totalPixels)
                {
                    m_transferState.direction = 3u;
                    m_transferState.totalPixels = 0u;
                }
            }

            if (m_transferState.direction != 0u)
            {
                flushPendingUploadToProd();
            }
        }

        void onDisplayFlipFromGameThread(uint64_t pmode, uint64_t dispfb1, uint64_t display1, uint64_t dispfb2, uint64_t display2)
        {
            flushPendingUploadToProd();
            m_seenDisplayFlip = true;
            std::unique_lock<std::mutex> lock(m_queueMutex);
            if (m_completedFrames.size() >= 4u)
            {
                m_queueCv.wait_for(lock, std::chrono::milliseconds(25), [this]() {
                    return m_completedFrames.size() < 4u || m_shuttingDown.load(std::memory_order_acquire);
                });
            }
            if (m_prodCmds.empty() && !m_completedFrames.empty())
            {
                CompletedFrame &last = m_completedFrames.back();
                last.hasFlipRegs = true;
                last.pmode = pmode;
                last.dispfb1 = dispfb1;
                last.display1 = display1;
                last.dispfb2 = dispfb2;
                last.display2 = display2;
            }
            else if (m_prodCmds.empty() && m_hasLatchedFlipRegs &&
                     m_completedFrames.empty() && dispfb1 == m_lastQueuedDispfb1)
            {
                // Deduplicate redundant second-register (DISPFB2) flip of an already-queued frame
                m_latchedPmode = pmode;
                m_latchedDispfb2 = dispfb2;
                m_latchedDisplay2 = display2;
                return;
            }
            else
            {
                const bool isRealRenderedFrame = !m_prodCmds.empty();
                if (isRealRenderedFrame)
                    m_lastQueuedDispfb1 = dispfb1;
                CompletedFrame f{};
                if (!m_freeFrames.empty())
                {
                    f = std::move(m_freeFrames.back());
                    m_freeFrames.pop_back();
                    f.cmds.clear();
                    f.vertArena.clear();
                    f.uploadArena.clear();
                    f.palArena.clear();
                }
                f.cmds.swap(m_prodCmds);
                f.vertArena.swap(m_prodVertArena);
                f.uploadArena.swap(m_prodUploadArena);
                f.palArena.swap(m_prodPalArena);
                f.hasFlipRegs = true;
                f.pmode = pmode;
                f.dispfb1 = dispfb1;
                f.display1 = display1;
                f.dispfb2 = dispfb2;
                f.display2 = display2;
                m_completedFrames.push_back(std::move(f));

                if (isRealRenderedFrame)
                {
                    m_realGameFramesAccum.fetch_add(1u, std::memory_order_relaxed);
                    const auto nowTp = std::chrono::steady_clock::now();
                    if (m_hasLastRealFrameTp)
                    {
                        const float dtMs = std::chrono::duration<float, std::milli>(nowTp - m_lastRealFrameTp).count();
                        if (dtMs >= 0.1f && dtMs <= 250.0f)
                        {
                            m_gameFrameTimesMs[m_gameFrameTimeHead] = dtMs;
                            m_gameFrameTimeHead = (m_gameFrameTimeHead + 1u) % kFrameTimeHistCap;
                            if (m_gameFrameTimeCount < kFrameTimeHistCap)
                                ++m_gameFrameTimeCount;
                        }
                    }
                    m_lastRealFrameTp = nowTp;
                    m_hasLastRealFrameTp = true;
                }
            }
            m_lastPalOffset = UINT32_MAX;
            m_queueCv.notify_all();
        }

        void Flush() override {}
        void TextureFlush() override {}
        void Sync(GSSyncReason reason) override
        {
            if (reason == GSSyncReason::Reset || (!m_seenDisplayFlip && reason == GSSyncReason::Finish))
            {
                commitProducerFrameNoFlip();
            }
        }

        PresentationFrame Present(const GSPresentationRequest &request) override
        {
            m_pendingPresentRequest = request;
            return {};
        }

        bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
        {
            flushPendingUploadToProd();
            Cmd cmd{};
            cmd.type = CmdType::Clear;
            cmd.drawState.context = context;
            cmd.clearRgba = rgba;
            m_prodCmds.push_back(cmd);
            return true;
        }

        uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (!dst || maxBytes == 0u || m_localToHostReadPos >= m_localToHostBuffer.size())
                return 0u;
            const size_t count = std::min<size_t>(maxBytes, m_localToHostBuffer.size() - m_localToHostReadPos);
            std::memcpy(dst, m_localToHostBuffer.data() + m_localToHostReadPos, count);
            m_localToHostReadPos += count;
            m_transferState.localToHostPendingBytes = m_localToHostBuffer.size() - m_localToHostReadPos;
            return static_cast<uint32_t>(count);
        }

        uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            return readVramSwizzled(m_tables, m_vram, psm, base, bw, x, y);
        }

        void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
        {
            flushPendingUploadToProd();
            writeVramSwizzled(m_tables, m_vram, psm, base, bw, x, y, value);
            Cmd cmd{};
            cmd.type = CmdType::WritePixelVram;
            cmd.transfer.bitbltbuf.dpsm = static_cast<uint8_t>(psm);
            cmd.transfer.bitbltbuf.dbp = base;
            cmd.transfer.bitbltbuf.dbw = static_cast<uint8_t>(bw);
            cmd.transfer.trxpos.dsax = static_cast<uint16_t>(x);
            cmd.transfer.trxpos.dsay = static_cast<uint16_t>(y);
            cmd.clearRgba = value;
            m_prodCmds.push_back(cmd);
        }

        void SnapshotVram(std::vector<uint8_t> &out) const override
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (!m_vram || m_vramSize == 0u)
            {
                out.clear();
                return;
            }
            out.assign(m_vram, m_vram + m_vramSize);
        }

        GSTransferSnapshot GetTransferSnapshot() const override
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            GSTransferSnapshot s = m_transferState;
            s.localToHostPendingBytes = (m_localToHostReadPos < m_localToHostBuffer.size())
                                            ? (m_localToHostBuffer.size() - m_localToHostReadPos)
                                            : 0u;
            return s;
        }

        // =========================================================================
        // Main-Thread Save/Load State Support (binary-compatible with GSGlBackend)
        // =========================================================================

        struct VkSavedState
        {
            std::vector<uint8_t> vram;
            std::array<uint16_t, 512> clut{};
            std::array<uint32_t, 2> clutCbp{};
            bool hasLatchedFlipRegs = false;
            uint64_t latchedPmode = 0u;
            uint64_t latchedDispfb1 = 0u;
            uint64_t latchedDisplay1 = 0u;
            uint64_t latchedDispfb2 = 0u;
            uint64_t latchedDisplay2 = 0u;
            uint64_t lastVsyncTick = 0u;
        };

        void saveStateOnVkThread(VkSavedState &out)
        {
            out = {};
            if (!m_vkReady)
            {
                if (m_vram && m_vramSize > 0u)
                    out.vram.assign(m_vram, m_vram + m_vramSize);
                return;
            }

            vkDeviceWaitIdle(m_device);
            beginOneShotRecording();

            std::deque<CompletedFrame> frames;
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                frames.swap(m_completedFrames);
            }
            for (CompletedFrame &f : frames)
            {
                if (!f.cmds.empty())
                    executeCommandsOnVk(f.cmds, f.vertArena, f.uploadArena, f.palArena);
                if (f.hasFlipRegs)
                {
                    m_hasLatchedFlipRegs = true;
                    m_latchedPmode = f.pmode;
                    m_latchedDispfb1 = f.dispfb1;
                    m_latchedDisplay1 = f.display1;
                    m_latchedDispfb2 = f.dispfb2;
                    m_latchedDisplay2 = f.display2;
                }
            }
            if (!m_prodCmds.empty())
            {
                executeCommandsOnVk(m_prodCmds, m_prodVertArena, m_prodUploadArena, m_prodPalArena);
                m_prodCmds.clear();
                m_prodVertArena.clear();
                m_prodUploadArena.clear();
                m_prodPalArena.clear();
                m_lastPalOffset = UINT32_MAX;
                m_lastPalHash = 0u;
            }

            materializeLinearUploads(0u, 511u);

            std::vector<RenderTarget *> liveRts;
            liveRts.reserve(m_renderTargets.size());
            for (auto &kv : m_renderTargets)
            {
                RenderTarget &rt = kv.second;
                if (rt.lastGpuWriteSeq > 0u && rt.maxWrittenY > 0u && isRtLiveOnPages(rt, rt.startPage, rt.startPage))
                    liveRts.push_back(&rt);
            }
            std::sort(liveRts.begin(), liveRts.end(), [](const RenderTarget *a, const RenderTarget *b) {
                return a->lastGpuWriteSeq < b->lastGpuWriteSeq;
            });
            for (RenderTarget *rtPtr : liveRts)
            {
                RenderTarget &rt = *rtPtr;
                if (rt.maxWrittenY == 0u)
                    continue;
                const uint32_t safeH = std::min<uint32_t>(rt.maxWrittenY, rt.height);
                GSTransferCommand tr{};
                tr.bitbltbuf.sbp = rt.fbpBlock;
                tr.bitbltbuf.sbw = static_cast<uint8_t>(std::max<uint32_t>(rt.fbw, 1u));
                tr.bitbltbuf.spsm = rt.psm;
                tr.bitbltbuf.dbp = rt.fbpBlock;
                tr.bitbltbuf.dbw = static_cast<uint8_t>(std::max<uint32_t>(rt.fbw, 1u));
                tr.bitbltbuf.dpsm = rt.psm;
                tr.trxpos.ssax = 0u;
                tr.trxpos.ssay = 0u;
                tr.trxpos.dsax = 0u;
                tr.trxpos.dsay = 0u;
                tr.trxreg.rrw = static_cast<uint16_t>(rt.width);
                tr.trxreg.rrh = static_cast<uint16_t>(safeH);
                readbackRtRegionToVkVram(rt, tr);
            }
            submitAndWaitOneShotRecording();

            out.vram = m_vkVram;
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                out.clut = m_clut;
                out.clutCbp = m_clutCbp;
            }
            out.hasLatchedFlipRegs = m_hasLatchedFlipRegs;
            out.latchedPmode = m_latchedPmode;
            out.latchedDispfb1 = m_latchedDispfb1;
            out.latchedDisplay1 = m_latchedDisplay1;
            out.latchedDispfb2 = m_latchedDispfb2;
            out.latchedDisplay2 = m_latchedDisplay2;
            out.lastVsyncTick = m_lastVsyncTick;
        }

        void loadStateOnVkThread(const VkSavedState &in)
        {
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                m_completedFrames.clear();
                m_clut = in.clut;
                m_clutCbp = in.clutCbp;
                ++m_clutGen;
                m_transfer = {};
                m_transferState = {};
                m_pendingUploadBytes.clear();
                m_localToHostBuffer.clear();
                m_localToHostReadPos = 0u;
            }
            m_queueCv.notify_all();
            m_prodCmds.clear();
            m_prodVertArena.clear();
            m_prodUploadArena.clear();
            m_prodPalArena.clear();
            m_lastPalCacheKey = {};
            m_lastPalOffset = UINT32_MAX;
            m_lastPalHash = 0u;

            if (m_vram && !in.vram.empty())
            {
                const size_t n = std::min<size_t>(in.vram.size(), m_vramSize);
                std::memcpy(m_vram, in.vram.data(), n);
            }
            if (!m_vkReady)
                return;

            vkDeviceWaitIdle(m_device);
            destroyCachedTexturesAndTargets();
            for (uint32_t fi = 0; fi < kMaxFramesInFlight; ++fi)
                flushTrash(fi);

            m_vkVram = in.vram;
            if (m_vkVram.size() < PS2_GS_VRAM_SIZE)
                m_vkVram.resize(PS2_GS_VRAM_SIZE, 0u);

            const uint64_t seq = ++m_seq;
            m_vkPageRtOwner.fill(UINT32_MAX);
            m_vkPageRtSeq.fill(0u);
            m_scratchValid = false;
            m_scratchAlphaValid = false;
            for (uint32_t p = 0u; p < 512u; ++p)
            {
                ++m_vkPageGen[p];
                m_vkPageUploadSeq[p] = seq;
                m_vkDirectUploadSeq[p] = seq;
            }

            m_hasLatchedFlipRegs = in.hasLatchedFlipRegs;
            m_seenDisplayFlip = in.hasLatchedFlipRegs;
            m_latchedPmode = in.latchedPmode;
            m_latchedDispfb1 = in.latchedDispfb1;
            m_latchedDisplay1 = in.latchedDisplay1;
            m_latchedDispfb2 = in.latchedDispfb2;
            m_latchedDisplay2 = in.latchedDisplay2;
            m_lastVsyncTick = in.lastVsyncTick;
            m_hasCachedDisplayRt = false;
            m_hasLastRealFrameTp = false;
            m_lastQueuedDispfb1 = UINT64_MAX;
        }

        // =========================================================================
        // Main-Thread Vulkan Frame Execution, CAS 16:9 Present & ImGui UI
        // =========================================================================

        uint32_t consumePresentedFrameCount()
        {
            const uint32_t n = m_presentedFramesAccum;
            m_presentedFramesAccum = 0u;
            return n;
        }

        uint32_t consumeRealGameFrameCount()
        {
            return m_realGameFramesAccum.exchange(0u, std::memory_order_relaxed);
        }

        void copyGameFrameTimeHistory(std::vector<float> &outOrderedMs, float &out1PctLowFps, float &outAvgMs) const
        {
            std::vector<float> sorted;
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                const size_t n = m_gameFrameTimeCount;
                outOrderedMs.resize(n);
                if (n == 0u)
                {
                    out1PctLowFps = 0.0f;
                    outAvgMs = 0.0f;
                    return;
                }
                const size_t start = (m_gameFrameTimeHead + kFrameTimeHistCap - n) % kFrameTimeHistCap;
                double sum = 0.0;
                for (size_t i = 0; i < n; ++i)
                {
                    const float v = m_gameFrameTimesMs[(start + i) % kFrameTimeHistCap];
                    outOrderedMs[i] = v;
                    sum += static_cast<double>(v);
                }
                outAvgMs = static_cast<float>(sum / static_cast<double>(n));
                sorted = outOrderedMs;
            }
            std::sort(sorted.begin(), sorted.end(), std::greater<float>());
            const size_t n = sorted.size();
            const size_t worstCount = std::min<size_t>(n, std::max<size_t>(1u, n / 100u + (n >= 50u ? 1u : 0u)));
            double worstSum = 0.0;
            for (size_t i = 0; i < worstCount; ++i)
                worstSum += static_cast<double>(sorted[i]);
            const float worstAvgMs = static_cast<float>(worstSum / static_cast<double>(worstCount));
            out1PctLowFps = (worstAvgMs > 0.05f) ? (1000.0f / worstAvgMs) : 0.0f;
        }

        void renderAndPresentFrame(const std::function<void()> &drawUiFn,
                                   const ToastOverlay &toast)
        {
            if (!m_vkReady)
                return;

            int fbW = 0, fbH = 0;
            ps2_vk_host::getFramebufferSize(fbW, fbH);
            const bool isMinimized = (m_window && glfwGetWindowAttrib(m_window, GLFW_ICONIFIED) != 0);
            if (isMinimized || fbW <= 0 || fbH <= 0)
            {
                // Drain excess queued GS frames so gameThread never stalls while minimized,
                // and skip all Vulkan submissions so GPU usage stays at 0%.
                {
                    std::lock_guard<std::mutex> lock(m_queueMutex);
                    while (m_completedFrames.size() > 1u)
                    {
                        CompletedFrame drop = std::move(m_completedFrames.front());
                        m_completedFrames.pop_front();
                        if (m_freeFrames.size() < 6u)
                        {
                            drop.cmds.clear();
                            drop.vertArena.clear();
                            drop.uploadArena.clear();
                            drop.palArena.clear();
                            drop.hasFlipRegs = false;
                            m_freeFrames.push_back(std::move(drop));
                        }
                    }
                }
                m_queueCv.notify_all();
                return;
            }

            if (ps2_vk_host::consumeFramebufferResized())
            {
                if (!recreateSwapchain())
                    return;
            }

            if (m_swapchain == VK_NULL_HANDLE)
            {
                return;
            }

            const auto renderStart = std::chrono::steady_clock::now();
            m_curFrameBatches = 0u;
            m_curFrameVerts = 0u;

            const uint32_t fi = m_frameIndex;
            vkWaitForFences(m_device, 1, &m_inFlightFences[fi], VK_TRUE, UINT64_MAX);
            flushTrash(fi);

            // Recycle overflow descriptor pools created in this slot two frames ago
            for (VkDescriptorPool p : m_overflowPools[fi])
                vkDestroyDescriptorPool(m_device, p, nullptr);
            m_overflowPools[fi].clear();

            vkResetDescriptorPool(m_device, m_descPools[fi], 0);
            m_frameDescCache[fi].clear();
            vkResetCommandPool(m_device, m_cmdPools[fi], 0);
            m_vboRings[fi].offset = 0u;
            m_stagingRings[fi].offset = 0u;
            m_activeFi = fi;
            m_activeCmd = m_cmdBufs[fi];
            m_rpActive = false;
            m_rpCurColor = VK_NULL_HANDLE;
            m_rpCurDepth = VK_NULL_HANDLE;
            m_rpStateValid = false;
            m_rpBoundPipe = VK_NULL_HANDLE;
            m_rpBoundDesc = VK_NULL_HANDLE;
            m_rpBoundVbo = VK_NULL_HANDLE;
            m_oneShotMode = false;
            m_scratchValid = false;
            m_scratchAlphaValid = false;

            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            if (vkBeginCommandBuffer(m_activeCmd, &bi) != VK_SUCCESS)
            {
                m_activeCmd = VK_NULL_HANDLE;
                return;
            }

            // Execute completed PS2 GS frames onto GPU render targets
            DisplayResult disp = processPendingFramesOnVk(m_pendingPresentRequest);
            endActiveRenderPass();

            if (disp.rt && disp.rt->tex.img != VK_NULL_HANDLE)
            {
                transitionTexLayout(disp.rt->tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }

            VkTex *presentColorTex = (disp.rt && disp.rt->tex.img != VK_NULL_HANDLE) ? &disp.rt->tex : nullptr;
            VkImageView presentColorView = (presentColorTex) ? presentColorTex->view : VK_NULL_HANDLE;
            uint32_t presentTexW = std::max<uint32_t>(1u, disp.texW);
            uint32_t presentTexH = std::max<uint32_t>(1u, disp.texH);
            uint32_t presentDispW = std::max<uint32_t>(1u, disp.dispW);
            uint32_t presentDispH = std::max<uint32_t>(1u, disp.dispH);

            // Acquire swapchain image (exclude VSync wait from pure Render ms)
            const auto acqStart = std::chrono::steady_clock::now();
            uint32_t imgIdx = 0;
            VkResult acq = vkAcquireNextImageKHR(m_device, m_swapchain, UINT64_MAX, m_imageAvailSems[fi], VK_NULL_HANDLE, &imgIdx);
            const auto acqDur = std::chrono::steady_clock::now() - acqStart;
            if (acq == VK_ERROR_OUT_OF_DATE_KHR)
            {
                endRecordingAndSubmitIdle();
                recreateSwapchain();
                return;
            }
            else if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR)
            {
                endRecordingAndSubmitIdle();
                return;
            }

            // Compute present rect & push constants once (shared by interpolated and real frames)
            PresentPushConstants ppc{};
            const float screenW = static_cast<float>(m_swapExtent.width);
            const float screenH = static_cast<float>(m_swapExtent.height);
            {
                float dstW = screenW;
                float dstH = screenH;
                if (m_gfxConfig.aspectMode != 2)
                {
                    float targetAspect = 16.0f / 9.0f;
                    if (m_gfxConfig.aspectMode == 1) targetAspect = 4.0f / 3.0f;
                    else if (m_gfxConfig.aspectMode == 3) targetAspect = 21.0f / 9.0f;
                    else if (m_gfxConfig.aspectMode == 4) targetAspect = 32.0f / 9.0f;
                    dstW = screenW;
                    dstH = screenW / targetAspect;
                    if (dstH > screenH)
                    {
                        dstH = screenH;
                        dstW = screenH * targetAspect;
                    }
                }
                const float px0 = (screenW - dstW) * 0.5f;
                const float py0 = (screenH - dstH) * 0.5f;
                const float px1 = px0 + dstW;
                const float py1 = py0 + dstH;
                m_lastPresentX = px0;
                m_lastPresentY = py0;
                m_lastPresentW = dstW;
                m_lastPresentH = dstH;

                ppc.x0 = (px0 / screenW) * 2.0f - 1.0f;
                ppc.y0 = (py0 / screenH) * 2.0f - 1.0f;
                ppc.x1 = (px1 / screenW) * 2.0f - 1.0f;
                ppc.y1 = (py1 / screenH) * 2.0f - 1.0f;
                ppc.uvMaxX = static_cast<float>(presentDispW) / static_cast<float>(presentTexW);
                ppc.uvMaxY = static_cast<float>(presentDispH) / static_cast<float>(presentTexH);
                ppc.texelX = 1.0f / static_cast<float>(presentTexW);
                ppc.texelY = 1.0f / static_cast<float>(presentTexH);
                ppc.sharpness = m_gfxConfig.casSharpness;
                ppc.fxaaEnabled = m_gfxConfig.fxaa ? 1.0f : 0.0f;
                ppc.gamma = m_gfxConfig.gamma;
                ppc.contrast = m_gfxConfig.contrast;
                ppc.saturation = m_gfxConfig.saturation;
                ppc.colorTemp = m_gfxConfig.colorTemp;
                ppc.bloomBoost = static_cast<float>(m_gfxConfig.bloomLevel - 5) * 0.20f;
                ppc.shadowSoftness = static_cast<float>(m_gfxConfig.shadowSoftness);
            }

            // Begin swapchain render pass (clears to black)
            VkClearValue clearCol{};
            clearCol.color.float32[0] = 0.0f;
            clearCol.color.float32[1] = 0.0f;
            clearCol.color.float32[2] = 0.0f;
            clearCol.color.float32[3] = 1.0f;

            VkRenderPassBeginInfo rpBi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            rpBi.renderPass = m_rpSwapchain;
            rpBi.framebuffer = m_swapFramebuffers[imgIdx];
            rpBi.renderArea.offset = {0, 0};
            rpBi.renderArea.extent = m_swapExtent;
            rpBi.clearValueCount = 1;
            rpBi.pClearValues = &clearCol;
            vkCmdBeginRenderPass(m_activeCmd, &rpBi, VK_SUBPASS_CONTENTS_INLINE);

            VkViewport vp{};
            vp.x = 0.0f;
            vp.y = 0.0f;
            vp.width = screenW;
            vp.height = screenH;
            vp.minDepth = 0.0f;
            vp.maxDepth = 1.0f;
            vkCmdSetViewport(m_activeCmd, 0, 1, &vp);

            VkRect2D sc{};
            sc.offset = {0, 0};
            sc.extent = m_swapExtent;
            vkCmdSetScissor(m_activeCmd, 0, 1, &sc);

            if (disp.rt && disp.rt->tex.view != VK_NULL_HANDLE && m_pipePresentCas != VK_NULL_HANDLE)
            {
                VkDescriptorSet ds = allocDescSet(presentColorView, m_samplers[1][0][0],
                                                  m_whiteTex.view, m_samplers[0][0][0]);
                vkCmdBindPipeline(m_activeCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipePresentCas);
                vkCmdBindDescriptorSets(m_activeCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeLayoutPresent, 0, 1, &ds, 0, nullptr);
                vkCmdPushConstants(m_activeCmd, m_pipeLayoutPresent, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                   0, sizeof(PresentPushConstants), &ppc);
                vkCmdDraw(m_activeCmd, 6, 1, 0, 0);
            }

#if defined(PS2X_ENABLE_DEBUG_UI)
            if (m_imguiReady)
            {
                ImGui_ImplVulkan_NewFrame();
                ImGui_ImplGlfw_NewFrame();
                ImGui::NewFrame();

                if (drawUiFn)
                    drawUiFn();

                if (toast.active && !toast.text.empty())
                {
                    ImDrawList *fg = ImGui::GetForegroundDrawList();
                    const ImVec2 txtSz = ImGui::CalcTextSize(toast.text.c_str());
                    const ImVec2 p0(16.0f, 36.0f);
                    const ImVec2 p1(p0.x + txtSz.x + 28.0f, p0.y + txtSz.y + 18.0f);
                    fg->AddRectFilled(p0, p1, IM_COL32(10, 12, 16, 220), 4.0f);
                    fg->AddRect(p0, p1, IM_COL32(toast.r, toast.g, toast.b, toast.a), 4.0f, 0, 1.5f);
                    fg->AddText(ImVec2(p0.x + 14.0f, p0.y + 9.0f),
                                IM_COL32(toast.r, toast.g, toast.b, toast.a),
                                toast.text.c_str());
                }

                ImGui::Render();
                ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), m_activeCmd);
            }
#else
            (void)drawUiFn;
            (void)toast;
#endif

            vkCmdEndRenderPass(m_activeCmd);

            if (vkEndCommandBuffer(m_activeCmd) != VK_SUCCESS)
            {
                m_activeCmd = VK_NULL_HANDLE;
                return;
            }

            vkResetFences(m_device, 1, &m_inFlightFences[fi]);
            VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.waitSemaphoreCount = 1;
            si.pWaitSemaphores = &m_imageAvailSems[fi];
            si.pWaitDstStageMask = &waitStage;
            si.commandBufferCount = 1;
            si.pCommandBuffers = &m_activeCmd;
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores = &m_renderFinishedSems[imgIdx];
            vkQueueSubmit(m_graphicsQueue, 1, &si, m_inFlightFences[fi]);

            const auto renderEnd = std::chrono::steady_clock::now();
            const double rawRenderMs = std::chrono::duration<double, std::milli>((renderEnd - renderStart) - acqDur).count();
            m_lastFrameRenderMs = (m_lastFrameRenderMs <= 0.0) ? rawRenderMs : (m_lastFrameRenderMs * 0.8 + rawRenderMs * 0.2);

            VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
            pi.waitSemaphoreCount = 1;
            pi.pWaitSemaphores = &m_renderFinishedSems[imgIdx];
            pi.swapchainCount = 1;
            pi.pSwapchains = &m_swapchain;
            pi.pImageIndices = &imgIdx;
            VkResult pres = vkQueuePresentKHR(m_presentQueue, &pi);

            m_activeCmd = VK_NULL_HANDLE;
            m_frameIndex = (m_frameIndex + 1u) % kMaxFramesInFlight;
            if (m_curFrameBatches > 0u)
            {
                m_lastFrameBatches = m_curFrameBatches;
                m_lastFrameVerts = m_curFrameVerts;
            }

            m_presentedFramesAccum += 1u;
            if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR)
            {
                recreateSwapchain();
            }
        }

    private:
        static constexpr uint32_t kMaxFramesInFlight = 2u;
        static constexpr VkDeviceSize kVboRingSize = 32ull * 1024ull * 1024ull;
        static constexpr VkDeviceSize kStagingRingSize = 32ull * 1024ull * 1024ull;
        static constexpr VkDeviceSize kReadbackBufSize = 16ull * 1024ull * 1024ull;

        enum class CmdType : uint8_t
        {
            Draw,
            Upload,
            LocalToLocal,
            Clear,
            WritePixelVram,
            Reset
        };

        struct Cmd
        {
            CmdType type = CmdType::Draw;
            GSDrawState drawState{};
            GSTransferCommand transfer{};
            uint32_t vertOffset = 0u;
            uint32_t vertCount = 0u;
            uint32_t uploadOffset = 0u;
            uint32_t uploadSize = 0u;
            uint32_t palOffset = UINT32_MAX;
            uint64_t palHash = 0u;
            uint32_t clearRgba = 0u;
        };

        struct PalCacheKey
        {
            uint64_t clutGen = 0u;
            uint8_t psm = 0u;
            uint8_t cpsm = 0u;
            uint8_t csm = 0u;
            uint8_t csa = 0u;
            uint8_t ta0 = 0u;
            uint8_t ta1 = 0u;
            uint8_t aem = 0u;
        };

        struct GpuVertex
        {
            float x, y, z;
            float s, t, q;
            float r, g, b, a;
            float fog;
        };

        struct alignas(16) MainPushConstants
        {
            float fogR, fogG, fogB, zBias;
            float clampMinU, clampMaxU, clampMinV, clampMaxV;
            float texW, texH, uvScaleX, uvScaleY;
            float aref, fixAlpha;
            uint32_t flags0;
            uint32_t flags1;
        };
        static_assert(sizeof(MainPushConstants) == 64);

        struct alignas(16) PresentPushConstants
        {
            float x0, y0, x1, y1;
            float uvMaxX, uvMaxY;
            float texelX, texelY;
            float sharpness;
            float fxaaEnabled;
            float gamma;
            float contrast;
            float saturation;
            float colorTemp;
            float bloomBoost;
            float shadowSoftness;
        };
        static_assert(sizeof(PresentPushConstants) == 64);

        struct VkTex
        {
            VkImage img = VK_NULL_HANDLE;
            VkDeviceMemory mem = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
            uint32_t w = 0u;
            uint32_t h = 0u;
            VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
            VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
            VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
            bool slabBacked = false;
            uint8_t promptKind = 0u;
        };

        struct MemSlab
        {
            VkDeviceMemory mem = VK_NULL_HANDLE;
            uint32_t memType = UINT32_MAX;
            VkDeviceSize size = 0u;
            VkDeviceSize used = 0u;
        };

        struct VkBuf
        {
            VkBuffer buf = VK_NULL_HANDLE;
            VkDeviceMemory mem = VK_NULL_HANDLE;
            void *mapped = nullptr;
            VkDeviceSize size = 0u;
            VkDeviceSize offset = 0u;
        };

        struct TrashItem
        {
            VkImage img = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
            VkDeviceMemory mem = VK_NULL_HANDLE;
            VkFramebuffer fb = VK_NULL_HANDLE;
        };

        struct RenderTarget
        {
            uint32_t fbpBlock = 0u;
            uint32_t fbw = 0u;
            uint32_t width = 0u;
            uint32_t height = 0u;
            uint8_t psm = GS_PSM_CT32;
            VkTex tex{};
            uint32_t startPage = 0u;
            uint32_t endPage = 0u;
            uint32_t maxWrittenY = 0u;
            uint64_t lastGpuWriteSeq = 0u;
            uint64_t lastCpuSyncSeq = 0u;
            uint64_t lastCpuReadbackSeq = 0u;
            uint32_t syncedW = 0u;
            uint32_t syncedH = 0u;
            bool gToADoneThisPass = false;
        };

        struct DepthTarget
        {
            uint32_t zbpBlock = 0u;
            uint32_t width = 0u;
            uint32_t height = 0u;
            VkTex tex{};
        };

        struct GpuL2lEntry
        {
            VkTex srcTex{};
            VkTex resolvedTex{};
            uint32_t w = 0u;
            uint32_t h = 0u;
            uint32_t texW = 0u;
            uint32_t texH = 0u;
            uint8_t spsm = 0u;
            uint8_t dpsm = 0u;
            uint32_t dbpStartPage = 0u;
            uint32_t dbpEndPage = 0u;
            uint64_t seq = 0u;
            uint64_t resolvedSeq = 0u;
            uint64_t resolvedPalHash = 0u;
        };

        struct TexCacheKey
        {
            uint32_t tbp0 = 0u;
            uint16_t texW = 0u;
            uint16_t texH = 0u;
            uint8_t tbw = 0u;
            uint8_t psm = 0u;
            uint32_t texaPacked = 0u;
            uint64_t palHash = 0u;

            bool operator==(const TexCacheKey &o) const
            {
                return tbp0 == o.tbp0 && texW == o.texW && texH == o.texH &&
                       tbw == o.tbw && psm == o.psm && texaPacked == o.texaPacked && palHash == o.palHash;
            }
        };

        struct TexCacheKeyHash
        {
            size_t operator()(const TexCacheKey &k) const noexcept
            {
                uint64_t h = k.tbp0 * 2654435761ull;
                h ^= (static_cast<uint64_t>(k.texW) << 16) ^ (static_cast<uint64_t>(k.texH) << 32);
                h ^= (static_cast<uint64_t>(k.tbw) << 48) ^ (static_cast<uint64_t>(k.psm) << 56);
                h ^= k.palHash * 1099511628211ull;
                h ^= k.texaPacked * 0x9E3779B97F4A7C15ull;
                return static_cast<size_t>(h ^ (h >> 33));
            }
        };

        struct TexCacheEntry
        {
            VkTex tex{};
            uint32_t startPage = 0u;
            uint32_t endPage = 0u;
            uint64_t pageGenHash = 0u;
            uint64_t lastUsedSeq = 0u;
        };

        struct TexHashKey
        {
            uint64_t contentHash = 0u;
            uint16_t texW = 0u;
            uint16_t texH = 0u;
            uint16_t uploadRrw = 0u;
            uint16_t uploadRrh = 0u;
            uint8_t tbw = 0u;
            uint8_t psm = 0u;
            uint8_t uploadDbw = 0u;
            uint8_t uploadDpsm = 0u;
            uint32_t texaPacked = 0u;
            uint64_t palHash = 0u;

            bool operator==(const TexHashKey &o) const
            {
                return contentHash == o.contentHash && texW == o.texW && texH == o.texH &&
                       uploadRrw == o.uploadRrw && uploadRrh == o.uploadRrh &&
                       tbw == o.tbw && psm == o.psm && uploadDbw == o.uploadDbw && uploadDpsm == o.uploadDpsm &&
                       texaPacked == o.texaPacked && palHash == o.palHash;
            }
        };

        struct TexHashKeyHash
        {
            size_t operator()(const TexHashKey &k) const noexcept
            {
                uint64_t h = k.contentHash;
                h ^= (static_cast<uint64_t>(k.texW) << 16) ^ (static_cast<uint64_t>(k.texH) << 32);
                h ^= (static_cast<uint64_t>(k.uploadRrw) << 8) ^ (static_cast<uint64_t>(k.uploadRrh) << 24);
                h ^= (static_cast<uint64_t>(k.tbw) << 48) ^ (static_cast<uint64_t>(k.psm) << 56);
                h ^= (static_cast<uint64_t>(k.uploadDbw) << 40) ^ (static_cast<uint64_t>(k.uploadDpsm) << 52);
                h ^= k.palHash * 1099511628211ull;
                h ^= k.texaPacked * 0x9E3779B97F4A7C15ull;
                return static_cast<size_t>(h ^ (h >> 33));
            }
        };

        struct TexHashEntry
        {
            VkTex tex{};
            uint64_t lastUsedSeq = 0u;
        };

        struct UploadSlot
        {
            uint32_t dbp = 0u;
            uint32_t dbw = 0u;
            uint32_t rrw = 0u;
            uint32_t rrh = 0u;
            uint16_t dsax = 0u;
            uint16_t dsay = 0u;
            uint8_t dpsm = 0u;
            uint32_t startPage = 0u;
            uint32_t endPage = 0u;
            uint32_t blockMask = 0xFFFFFFFFu;
            uint64_t contentHash = 0u;
            uint64_t seq = 0u;
            bool swizzled = false;
            std::vector<uint8_t> linearBytes;
        };

        struct CompletedFrame
        {
            std::vector<Cmd> cmds;
            std::vector<GSVertex> vertArena;
            std::vector<uint8_t> uploadArena;
            std::vector<uint32_t> palArena;
            bool hasFlipRegs = false;
            uint64_t pmode = 0u;
            uint64_t dispfb1 = 0u;
            uint64_t display1 = 0u;
            uint64_t dispfb2 = 0u;
            uint64_t display2 = 0u;
        };

        struct BatchKey
        {
            uint32_t fbpBlock = 0u;
            uint32_t fbw = 0u;
            uint8_t fpsm = 0u;
            uint32_t fbmsk = 0u;
            uint32_t zbpBlock = 0u;
            uint8_t zpsm = 0u;
            uint8_t zmask = 0u;
            uint16_t scX0 = 0u, scY0 = 0u, scX1 = 0u, scY1 = 0u;
            uint64_t alpha = 0u;
            uint64_t test = 0u;
            uint64_t clamp = 0u;
            uint64_t fba = 0u;
            uint8_t tme = 0u;
            uint8_t abe = 0u;
            uint8_t fge = 0u;
            uint8_t pabe = 0u;
            uint8_t linear = 0u;
            uint8_t primKind = 0u;
            uint8_t fogR = 0u, fogG = 0u, fogB = 0u;
            uint32_t tbp0 = 0u;
            uint8_t tbw = 0u;
            uint8_t tpsm = 0u;
            uint8_t tfx = 0u;
            uint8_t tcc = 0u;
            uint16_t texW = 0u, texH = 0u;
            uint32_t texaPacked = 0u;
            uint64_t palHash = 0u;
            bool selfOverlap = false;

            bool operator==(const BatchKey &o) const
            {
                return std::memcmp(this, &o, sizeof(BatchKey)) == 0;
            }
        };

        struct FbKey
        {
            VkImageView color = VK_NULL_HANDLE;
            VkImageView depth = VK_NULL_HANDLE;
            bool operator==(const FbKey &o) const { return color == o.color && depth == o.depth; }
        };

        struct FbKeyHash
        {
            size_t operator()(const FbKey &k) const noexcept
            {
                uint64_t a = reinterpret_cast<uintptr_t>(k.color);
                uint64_t b = reinterpret_cast<uintptr_t>(k.depth);
                return static_cast<size_t>((a * 0x9E3779B97F4A7C15ull) ^ (b * 0xBF58476D1CE4E5B9ull));
            }
        };

        struct DescKey
        {
            VkImageView v0 = VK_NULL_HANDLE;
            VkSampler s0 = VK_NULL_HANDLE;
            VkImageView v1 = VK_NULL_HANDLE;
            VkSampler s1 = VK_NULL_HANDLE;
            bool operator==(const DescKey &o) const
            {
                return v0 == o.v0 && s0 == o.s0 && v1 == o.v1 && s1 == o.s1;
            }
        };

        struct DescKeyHash
        {
            size_t operator()(const DescKey &k) const noexcept
            {
                uint64_t h = reinterpret_cast<uintptr_t>(k.v0) * 0x9E3779B97F4A7C15ull;
                h ^= reinterpret_cast<uintptr_t>(k.s0) * 0xBF58476D1CE4E5B9ull;
                h ^= reinterpret_cast<uintptr_t>(k.v1) * 0x94D049BB133111EBull;
                h ^= reinterpret_cast<uintptr_t>(k.s1) * 0x2545F4914F6CDD1Dull;
                return static_cast<size_t>(h ^ (h >> 33));
            }
        };

        struct DisplayResult
        {
            RenderTarget *rt = nullptr;
            uint32_t texW = 0u;
            uint32_t texH = 0u;
            uint32_t dispW = 0u;
            uint32_t dispH = 0u;
            bool hasNewFrame = false;
        };

        // =========================================================================
        // Vulkan Initialization Helpers
        // =========================================================================

        bool createInstance()
        {
            uint32_t extCount = 0u;
            const char **glfwExts = glfwGetRequiredInstanceExtensions(&extCount);
            if (!glfwExts || extCount == 0u)
            {
                std::fprintf(stderr, "[GS:VK] glfwGetRequiredInstanceExtensions returned empty\n");
                return false;
            }
            std::vector<const char *> exts(glfwExts, glfwExts + extCount);

            std::vector<const char *> layers;
            if (const char *valEnv = std::getenv("PS2X_VK_VALIDATION"); valEnv && valEnv[0] == '1')
            {
                uint32_t propCount = 0u;
                vkEnumerateInstanceLayerProperties(&propCount, nullptr);
                std::vector<VkLayerProperties> props(propCount);
                vkEnumerateInstanceLayerProperties(&propCount, props.data());
                for (const auto &p : props)
                {
                    if (std::strcmp(p.layerName, "VK_LAYER_KHRONOS_validation") == 0)
                    {
                        layers.push_back("VK_LAYER_KHRONOS_validation");
                        break;
                    }
                }
            }

            VkApplicationInfo appInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
            appInfo.pApplicationName = "PS2Recomp";
            appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
            appInfo.pEngineName = "PS2GS_VK";
            appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
            uint32_t apiVer = VK_API_VERSION_1_0;
            if (auto pfnEnumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion")))
            {
                uint32_t supportedVer = VK_API_VERSION_1_0;
                if (pfnEnumVer(&supportedVer) == VK_SUCCESS)
                {
                    if (supportedVer >= VK_API_VERSION_1_3)
                        apiVer = VK_API_VERSION_1_3;
                    else if (supportedVer >= VK_API_VERSION_1_2)
                        apiVer = VK_API_VERSION_1_2;
                    else if (supportedVer >= VK_API_VERSION_1_1)
                        apiVer = VK_API_VERSION_1_1;
                }
            }
            appInfo.apiVersion = apiVer;

            VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
            ci.pApplicationInfo = &appInfo;
            ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
            ci.ppEnabledExtensionNames = exts.data();
            ci.enabledLayerCount = static_cast<uint32_t>(layers.size());
            ci.ppEnabledLayerNames = layers.empty() ? nullptr : layers.data();

            if (vkCreateInstance(&ci, nullptr, &m_instance) != VK_SUCCESS)
            {
                std::fprintf(stderr, "[GS:VK] vkCreateInstance failed\n");
                return false;
            }
            return true;
        }

        bool selectPhysicalDeviceAndQueue()
        {
            uint32_t count = 0u;
            vkEnumeratePhysicalDevices(m_instance, &count, nullptr);
            if (count == 0u)
            {
                std::fprintf(stderr, "[GS:VK] No Vulkan physical devices found\n");
                return false;
            }
            std::vector<VkPhysicalDevice> devs(count);
            vkEnumeratePhysicalDevices(m_instance, &count, devs.data());

            int bestScore = -1;
            for (VkPhysicalDevice pd : devs)
            {
                VkPhysicalDeviceProperties props{};
                VkPhysicalDeviceFeatures feats{};
                vkGetPhysicalDeviceProperties(pd, &props);
                vkGetPhysicalDeviceFeatures(pd, &feats);
                if (!feats.dualSrcBlend)
                    continue;

                uint32_t extCount = 0u;
                vkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount, nullptr);
                std::vector<VkExtensionProperties> exts(extCount);
                vkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount, exts.data());
                bool hasSwapchain = false;
                for (const auto &e : exts)
                {
                    if (std::strcmp(e.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0)
                    {
                        hasSwapchain = true;
                        break;
                    }
                }
                if (!hasSwapchain)
                    continue;

                uint32_t qfCount = 0u;
                vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfCount, nullptr);
                std::vector<VkQueueFamilyProperties> qfs(qfCount);
                vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfCount, qfs.data());

                uint32_t gfxQ = UINT32_MAX, presQ = UINT32_MAX;
                for (uint32_t i = 0; i < qfCount; ++i)
                {
                    VkBool32 presentSupport = VK_FALSE;
                    vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, m_surface, &presentSupport);
                    if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && presentSupport)
                    {
                        gfxQ = i;
                        presQ = i;
                        break;
                    }
                    if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && gfxQ == UINT32_MAX)
                        gfxQ = i;
                    if (presentSupport && presQ == UINT32_MAX)
                        presQ = i;
                }
                if (gfxQ == UINT32_MAX || presQ == UINT32_MAX)
                    continue;

                int score = (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ? 1000 : 100;
                if (gfxQ == presQ) score += 50;
                if (score > bestScore)
                {
                    bestScore = score;
                    m_physDevice = pd;
                    m_graphicsFamily = gfxQ;
                    m_presentFamily = presQ;
                    m_gpuName = props.deviceName;
                }
            }
            if (m_physDevice == VK_NULL_HANDLE)
            {
                std::fprintf(stderr, "[GS:VK] No suitable Vulkan GPU supporting dualSrcBlend & swapchain\n");
                return false;
            }
            return true;
        }

        bool createDevice()
        {
            uint32_t qfCount = 0u;
            vkGetPhysicalDeviceQueueFamilyProperties(m_physDevice, &qfCount, nullptr);
            std::vector<VkQueueFamilyProperties> qfs(qfCount);
            vkGetPhysicalDeviceQueueFamilyProperties(m_physDevice, &qfCount, qfs.data());
            const uint32_t gfxQCount = (m_graphicsFamily < qfCount)
                ? std::min<uint32_t>(std::max<uint32_t>(1u, qfs[m_graphicsFamily].queueCount), 3u)
                : 1u;

            float prios[3] = {1.0f, 1.0f, 1.0f};
            std::vector<VkDeviceQueueCreateInfo> qcis;
            VkDeviceQueueCreateInfo q0{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            q0.queueFamilyIndex = m_graphicsFamily;
            q0.queueCount = gfxQCount;
            q0.pQueuePriorities = prios;
            qcis.push_back(q0);
            if (m_presentFamily != m_graphicsFamily)
            {
                VkDeviceQueueCreateInfo q1{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
                q1.queueFamilyIndex = m_presentFamily;
                q1.queueCount = 1;
                q1.pQueuePriorities = prios;
                qcis.push_back(q1);
            }

            VkPhysicalDeviceFeatures supportedFeats{};
            vkGetPhysicalDeviceFeatures(m_physDevice, &supportedFeats);
            VkPhysicalDeviceProperties physProps{};
            vkGetPhysicalDeviceProperties(m_physDevice, &physProps);

            VkPhysicalDeviceFeatures feats{};
            feats.dualSrcBlend = VK_TRUE;
            m_anisoSupported = (supportedFeats.samplerAnisotropy == VK_TRUE);
            m_maxAniso = m_anisoSupported ? std::max(1.0f, physProps.limits.maxSamplerAnisotropy) : 1.0f;
            if (m_anisoSupported)
                feats.samplerAnisotropy = VK_TRUE;

            std::vector<const char *> devExts;
            devExts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);

            VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
            dci.queueCreateInfoCount = static_cast<uint32_t>(qcis.size());
            dci.pQueueCreateInfos = qcis.data();
            dci.enabledExtensionCount = static_cast<uint32_t>(devExts.size());
            dci.ppEnabledExtensionNames = devExts.data();
            dci.pEnabledFeatures = &feats;

            if (vkCreateDevice(m_physDevice, &dci, nullptr, &m_device) != VK_SUCCESS)
            {
                std::fprintf(stderr, "[GS:VK] vkCreateDevice failed\n");
                return false;
            }
            vkGetDeviceQueue(m_device, m_graphicsFamily, 0, &m_graphicsQueue);
            vkGetDeviceQueue(m_device, m_presentFamily, 0, &m_presentQueue);
            if (gfxQCount >= 2u)
                vkGetDeviceQueue(m_device, m_graphicsFamily, 1, &m_auxQueue);
            else
                m_auxQueue = m_graphicsQueue;
            if (gfxQCount >= 3u)
                vkGetDeviceQueue(m_device, m_graphicsFamily, 2, &m_acquireQueue);
            else
                m_acquireQueue = m_auxQueue;
            return true;
        }

        uint32_t findMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags props) const
        {
            VkPhysicalDeviceMemoryProperties mp{};
            vkGetPhysicalDeviceMemoryProperties(m_physDevice, &mp);
            for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
            {
                if ((typeFilter & (1u << i)) && ((mp.memoryTypes[i].propertyFlags & props) == props))
                    return i;
            }
            return UINT32_MAX;
        }

        bool chooseSwapSurfaceFormat(VkSurfaceFormatKHR &outFmt) const
        {
            uint32_t fmtCount = 0u;
            vkGetPhysicalDeviceSurfaceFormatsKHR(m_physDevice, m_surface, &fmtCount, nullptr);
            if (fmtCount == 0u)
                return false;
            std::vector<VkSurfaceFormatKHR> fmts(fmtCount);
            vkGetPhysicalDeviceSurfaceFormatsKHR(m_physDevice, m_surface, &fmtCount, fmts.data());
            for (const auto &f : fmts)
            {
                if (f.format == VK_FORMAT_B8G8R8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                {
                    outFmt = f;
                    return true;
                }
            }
            for (const auto &f : fmts)
            {
                if (f.format == VK_FORMAT_R8G8B8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                {
                    outFmt = f;
                    return true;
                }
            }
            outFmt = fmts[0];
            return true;
        }

        bool createRenderPasses()
        {
            VkSurfaceFormatKHR surfFmt{};
            if (!chooseSwapSurfaceFormat(surfFmt))
                return false;
            m_swapFormat = surfFmt.format;
            m_swapColorSpace = surfFmt.colorSpace;

            // 1) Color + Depth offscreen render pass
            {
                VkAttachmentDescription atts[2]{};
                atts[0].format = VK_FORMAT_R8G8B8A8_UNORM;
                atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
                atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                atts[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                atts[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

                atts[1].format = VK_FORMAT_D32_SFLOAT;
                atts[1].samples = VK_SAMPLE_COUNT_1_BIT;
                atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                atts[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                atts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

                VkAttachmentReference colRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
                VkAttachmentReference depRef{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

                VkSubpassDescription sub{};
                sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
                sub.colorAttachmentCount = 1;
                sub.pColorAttachments = &colRef;
                sub.pDepthStencilAttachment = &depRef;

                VkSubpassDependency deps[2]{};
                deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
                deps[0].dstSubpass = 0;
                deps[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                deps[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

                deps[1].srcSubpass = 0;
                deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
                deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;

                VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
                rpci.attachmentCount = 2;
                rpci.pAttachments = atts;
                rpci.subpassCount = 1;
                rpci.pSubpasses = &sub;
                rpci.dependencyCount = 2;
                rpci.pDependencies = deps;
                if (vkCreateRenderPass(m_device, &rpci, nullptr, &m_rpColorDepth) != VK_SUCCESS)
                    return false;
            }

            // 2) Color-only offscreen render pass (GtoA, CLUT-L2L, Clear)
            {
                VkAttachmentDescription att{};
                att.format = VK_FORMAT_R8G8B8A8_UNORM;
                att.samples = VK_SAMPLE_COUNT_1_BIT;
                att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

                VkAttachmentReference colRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
                VkSubpassDescription sub{};
                sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
                sub.colorAttachmentCount = 1;
                sub.pColorAttachments = &colRef;

                VkSubpassDependency deps[2]{};
                deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
                deps[0].dstSubpass = 0;
                deps[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                deps[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

                deps[1].srcSubpass = 0;
                deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
                deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;

                VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
                rpci.attachmentCount = 1;
                rpci.pAttachments = &att;
                rpci.subpassCount = 1;
                rpci.pSubpasses = &sub;
                rpci.dependencyCount = 2;
                rpci.pDependencies = deps;
                if (vkCreateRenderPass(m_device, &rpci, nullptr, &m_rpColorOnly) != VK_SUCCESS)
                    return false;
            }

            // 3) Swapchain render pass (Present CAS + ImGui)
            {
                VkAttachmentDescription att{};
                att.format = m_swapFormat;
                att.samples = VK_SAMPLE_COUNT_1_BIT;
                att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

                VkAttachmentReference colRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
                VkSubpassDescription sub{};
                sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
                sub.colorAttachmentCount = 1;
                sub.pColorAttachments = &colRef;

                VkSubpassDependency dep{};
                dep.srcSubpass = VK_SUBPASS_EXTERNAL;
                dep.dstSubpass = 0;
                dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                dep.srcAccessMask = 0;
                dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

                VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
                rpci.attachmentCount = 1;
                rpci.pAttachments = &att;
                rpci.subpassCount = 1;
                rpci.pSubpasses = &sub;
                rpci.dependencyCount = 1;
                rpci.pDependencies = &dep;
                if (vkCreateRenderPass(m_device, &rpci, nullptr, &m_rpSwapchain) != VK_SUCCESS)
                    return false;
            }
            return true;
        }

        bool createDescriptorLayoutsAndSamplers()
        {
            VkDescriptorSetLayoutBinding bindings[2]{};
            bindings[0].binding = 0;
            bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            bindings[0].descriptorCount = 1;
            bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            bindings[1].binding = 1;
            bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            bindings[1].descriptorCount = 1;
            bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

            VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            ci.bindingCount = 2;
            ci.pBindings = bindings;
            if (vkCreateDescriptorSetLayout(m_device, &ci, nullptr, &m_dsLayout2Tex) != VK_SUCCESS)
                return false;

            for (int lin = 0; lin < 2; ++lin)
            {
                for (int ru = 0; ru < 2; ++ru)
                {
                    for (int rv = 0; rv < 2; ++rv)
                    {
                        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
                        sci.magFilter = lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                        sci.minFilter = lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
                        sci.addressModeU = ru ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                        sci.addressModeV = rv ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                        sci.maxLod = 1.0f;
                        if (vkCreateSampler(m_device, &sci, nullptr, &m_samplers[lin][ru][rv]) != VK_SUCCESS)
                            return false;
                    }
                }
            }
            static constexpr float kAnisoLevels[4] = {1.0f, 4.0f, 8.0f, 16.0f};
            for (int a = 0; a < 4; ++a)
            {
                for (int ru = 0; ru < 2; ++ru)
                {
                    for (int rv = 0; rv < 2; ++rv)
                    {
                        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
                        sci.magFilter = VK_FILTER_LINEAR;
                        sci.minFilter = VK_FILTER_LINEAR;
                        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
                        sci.addressModeU = ru ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                        sci.addressModeV = rv ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                        sci.maxLod = 1.0f;
                        if (m_anisoSupported && a > 0)
                        {
                            sci.anisotropyEnable = VK_TRUE;
                            sci.maxAnisotropy = std::min(kAnisoLevels[a], m_maxAniso);
                        }
                        if (vkCreateSampler(m_device, &sci, nullptr, &m_anisoSamplers[a][ru][rv]) != VK_SUCCESS)
                            return false;
                    }
                }
            }
            return true;
        }

        VkShaderModule createShaderModule(const uint32_t *words, size_t wordCount) const
        {
            VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            ci.codeSize = wordCount * sizeof(uint32_t);
            ci.pCode = words;
            VkShaderModule mod = VK_NULL_HANDLE;
            if (vkCreateShaderModule(m_device, &ci, nullptr, &mod) != VK_SUCCESS)
                return VK_NULL_HANDLE;
            return mod;
        }

        bool createShaderModulesAndLayouts()
        {
            m_modMainVert = createShaderModule(kSpvMainVert, sizeof(kSpvMainVert) / sizeof(uint32_t));
            m_modMainFrag = createShaderModule(kSpvMainFrag, sizeof(kSpvMainFrag) / sizeof(uint32_t));
            m_modGtoAFrag = createShaderModule(kSpvGtoAFrag, sizeof(kSpvGtoAFrag) / sizeof(uint32_t));
            m_modClutL2lFrag = createShaderModule(kSpvClutL2lFrag, sizeof(kSpvClutL2lFrag) / sizeof(uint32_t));
            m_modPresentVert = createShaderModule(kSpvPresentCasVert, sizeof(kSpvPresentCasVert) / sizeof(uint32_t));
            m_modPresentFrag = createShaderModule(kSpvPresentCasFrag, sizeof(kSpvPresentCasFrag) / sizeof(uint32_t));
            if (!m_modMainVert || !m_modMainFrag || !m_modGtoAFrag || !m_modClutL2lFrag ||
                !m_modPresentVert || !m_modPresentFrag)
                return false;

            {
                VkPushConstantRange pcr{};
                pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
                pcr.offset = 0;
                pcr.size = sizeof(MainPushConstants);
                VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
                plci.setLayoutCount = 1;
                plci.pSetLayouts = &m_dsLayout2Tex;
                plci.pushConstantRangeCount = 1;
                plci.pPushConstantRanges = &pcr;
                if (vkCreatePipelineLayout(m_device, &plci, nullptr, &m_pipeLayoutMain) != VK_SUCCESS)
                    return false;
            }
            {
                VkPushConstantRange pcr{};
                pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
                pcr.offset = 0;
                pcr.size = sizeof(PresentPushConstants);
                VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
                plci.setLayoutCount = 1;
                plci.pSetLayouts = &m_dsLayout2Tex;
                plci.pushConstantRangeCount = 1;
                plci.pPushConstantRanges = &pcr;
                if (vkCreatePipelineLayout(m_device, &plci, nullptr, &m_pipeLayoutPresent) != VK_SUCCESS)
                    return false;
            }

            VkPipelineCacheCreateInfo pcci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
            vkCreatePipelineCache(m_device, &pcci, nullptr, &m_pipeCache);
            return true;
        }

        void fillGpuVertexInput(VkPipelineVertexInputStateCreateInfo &vi,
                                VkVertexInputBindingDescription &bind,
                                VkVertexInputAttributeDescription attrs[4]) const
        {
            bind = {};
            bind.binding = 0;
            bind.stride = sizeof(GpuVertex);
            bind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

            attrs[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(GpuVertex, x))};
            attrs[1] = {1, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(GpuVertex, s))};
            attrs[2] = {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, static_cast<uint32_t>(offsetof(GpuVertex, r))};
            attrs[3] = {3, 0, VK_FORMAT_R32_SFLOAT, static_cast<uint32_t>(offsetof(GpuVertex, fog))};

            vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            vi.vertexBindingDescriptionCount = 1;
            vi.pVertexBindingDescriptions = &bind;
            vi.vertexAttributeDescriptionCount = 4;
            vi.pVertexAttributeDescriptions = attrs;
        }

        VkPipeline createOffscreenQuadPipeline(VkShaderModule fragMod, VkColorComponentFlags colorMask)
        {
            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = m_modMainVert;
            stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = fragMod;
            stages[1].pName = "main";

            VkPipelineVertexInputStateCreateInfo vi{};
            VkVertexInputBindingDescription bind{};
            VkVertexInputAttributeDescription attrs[4]{};
            fillGpuVertexInput(vi, bind, attrs);

            VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

            VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            vp.viewportCount = 1;
            vp.scissorCount = 1;

            VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            rs.cullMode = VK_CULL_MODE_NONE;
            rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            rs.lineWidth = 1.0f;

            VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

            VkPipelineColorBlendAttachmentState cba{};
            cba.blendEnable = VK_FALSE;
            cba.colorWriteMask = colorMask;

            VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            cb.attachmentCount = 1;
            cb.pAttachments = &cba;

            VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            dyn.dynamicStateCount = 2;
            dyn.pDynamicStates = dynStates;

            VkGraphicsPipelineCreateInfo pci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            pci.stageCount = 2;
            pci.pStages = stages;
            pci.pVertexInputState = &vi;
            pci.pInputAssemblyState = &ia;
            pci.pViewportState = &vp;
            pci.pRasterizationState = &rs;
            pci.pMultisampleState = &ms;
            pci.pColorBlendState = &cb;
            pci.pDynamicState = &dyn;
            pci.layout = m_pipeLayoutMain;
            pci.renderPass = m_rpColorOnly;
            pci.subpass = 0;

            VkPipeline pipe = VK_NULL_HANDLE;
            if (vkCreateGraphicsPipelines(m_device, m_pipeCache, 1, &pci, nullptr, &pipe) != VK_SUCCESS)
                return VK_NULL_HANDLE;
            return pipe;
        }

        bool createFixedPipelines()
        {
            m_pipeGtoA = createOffscreenQuadPipeline(m_modGtoAFrag, VK_COLOR_COMPONENT_A_BIT);
            m_pipeClutL2l = createOffscreenQuadPipeline(m_modClutL2lFrag,
                                                        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT);
            if (!m_pipeGtoA || !m_pipeClutL2l)
                return false;

            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = m_modPresentVert;
            stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = m_modPresentFrag;
            stages[1].pName = "main";

            VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

            VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            vp.viewportCount = 1;
            vp.scissorCount = 1;

            VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            rs.cullMode = VK_CULL_MODE_NONE;
            rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            rs.lineWidth = 1.0f;

            VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

            VkPipelineColorBlendAttachmentState cba{};
            cba.blendEnable = VK_FALSE;
            cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                 VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

            VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            cb.attachmentCount = 1;
            cb.pAttachments = &cba;

            VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            dyn.dynamicStateCount = 2;
            dyn.pDynamicStates = dynStates;

            VkGraphicsPipelineCreateInfo pci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            pci.stageCount = 2;
            pci.pStages = stages;
            pci.pVertexInputState = &vi;
            pci.pInputAssemblyState = &ia;
            pci.pViewportState = &vp;
            pci.pRasterizationState = &rs;
            pci.pMultisampleState = &ms;
            pci.pColorBlendState = &cb;
            pci.pDynamicState = &dyn;
            pci.layout = m_pipeLayoutPresent;
            pci.renderPass = m_rpSwapchain;
            pci.subpass = 0;

            if (vkCreateGraphicsPipelines(m_device, m_pipeCache, 1, &pci, nullptr, &m_pipePresentCas) != VK_SUCCESS)
                return false;
            return true;
        }

        VkPipeline getOrCreateMainPipeline(uint8_t primKind, uint32_t ztst, bool writeDepth,
                                           VkColorComponentFlags colorMask, uint8_t blendPreset)
        {
            const uint64_t key =
                (static_cast<uint64_t>(primKind & 3u)) |
                (static_cast<uint64_t>(ztst & 3u) << 2u) |
                (static_cast<uint64_t>(writeDepth ? 1u : 0u) << 4u) |
                (static_cast<uint64_t>(colorMask & 0xFu) << 5u) |
                (static_cast<uint64_t>(blendPreset & 0xFu) << 9u);

            if (key == m_lastPipeKey && m_lastPipe != VK_NULL_HANDLE)
                return m_lastPipe;
            auto it = m_mainPipelines.find(key);
            if (it != m_mainPipelines.end())
            {
                m_lastPipeKey = key;
                m_lastPipe = it->second;
                return it->second;
            }

            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = m_modMainVert;
            stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = m_modMainFrag;
            stages[1].pName = "main";

            VkPipelineVertexInputStateCreateInfo vi{};
            VkVertexInputBindingDescription bind{};
            VkVertexInputAttributeDescription attrs[4]{};
            fillGpuVertexInput(vi, bind, attrs);

            VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = (primKind == 0u) ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
                        : (primKind == 1u ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_POINT_LIST);

            VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            vp.viewportCount = 1;
            vp.scissorCount = 1;

            VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            rs.cullMode = VK_CULL_MODE_NONE;
            rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            rs.lineWidth = 1.0f;

            VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

            VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
            ds.depthTestEnable = VK_TRUE;
            ds.depthWriteEnable = writeDepth ? VK_TRUE : VK_FALSE;
            switch (ztst)
            {
            case 0: ds.depthCompareOp = VK_COMPARE_OP_NEVER; break;
            case 1: ds.depthCompareOp = VK_COMPARE_OP_ALWAYS; break;
            case 2: ds.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL; break;
            default: ds.depthCompareOp = VK_COMPARE_OP_GREATER; break;
            }

            VkPipelineColorBlendAttachmentState cba{};
            cba.colorWriteMask = colorMask;
            if (blendPreset == 0u)
            {
                cba.blendEnable = VK_FALSE;
            }
            else
            {
                cba.blendEnable = VK_TRUE;
                cba.colorBlendOp = VK_BLEND_OP_ADD;
                cba.alphaBlendOp = VK_BLEND_OP_ADD;
                cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
                switch (blendPreset)
                {
                case 1u: cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;            cba.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO; break;
                case 2u: cba.srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;           cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE; break;
                case 3u: cba.srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;           cba.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO; break;
                case 4u: cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC1_ALPHA;     cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA; break;
                case 5u: cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;            cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE; break;
                case 6u: cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC1_ALPHA;     cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE; cba.colorBlendOp = VK_BLEND_OP_REVERSE_SUBTRACT; break;
                case 7u: cba.srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA; cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA; break;
                case 8u: cba.srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA; cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE; break;
                case 9u: cba.srcColorBlendFactor = VK_BLEND_FACTOR_DST_COLOR;      cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE; break;
                case 10u: cba.srcColorBlendFactor = VK_BLEND_FACTOR_DST_COLOR;     cba.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO; break;
                case 11u: cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC1_ALPHA;    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO; break;
                case 12u: cba.srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA; cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE; cba.colorBlendOp = VK_BLEND_OP_REVERSE_SUBTRACT; break;
                case 13u: cba.srcColorBlendFactor = VK_BLEND_FACTOR_DST_ALPHA;      cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE; break;
                default: cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE; cba.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO; break;
                }
            }

            VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            cb.attachmentCount = 1;
            cb.pAttachments = &cba;

            VkDynamicState dynStates[3] = {
                VK_DYNAMIC_STATE_VIEWPORT,
                VK_DYNAMIC_STATE_SCISSOR,
                VK_DYNAMIC_STATE_BLEND_CONSTANTS};
            VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            dyn.dynamicStateCount = 3;
            dyn.pDynamicStates = dynStates;

            VkGraphicsPipelineCreateInfo pci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            pci.stageCount = 2;
            pci.pStages = stages;
            pci.pVertexInputState = &vi;
            pci.pInputAssemblyState = &ia;
            pci.pViewportState = &vp;
            pci.pRasterizationState = &rs;
            pci.pMultisampleState = &ms;
            pci.pDepthStencilState = &ds;
            pci.pColorBlendState = &cb;
            pci.pDynamicState = &dyn;
            pci.layout = m_pipeLayoutMain;
            pci.renderPass = m_rpColorDepth;
            pci.subpass = 0;

            VkPipeline pipe = VK_NULL_HANDLE;
            if (vkCreateGraphicsPipelines(m_device, m_pipeCache, 1, &pci, nullptr, &pipe) != VK_SUCCESS)
            {
                std::fprintf(stderr, "[GS:VK] Failed to create main pipeline key=0x%llx\n", static_cast<unsigned long long>(key));
                return VK_NULL_HANDLE;
            }
            m_mainPipelines.emplace(key, pipe);
            return pipe;
        }

        bool createHostBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuf &out) const
        {
            out = {};
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = size;
            bci.usage = usage;
            bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            if (vkCreateBuffer(m_device, &bci, nullptr, &out.buf) != VK_SUCCESS)
                return false;

            VkMemoryRequirements mr{};
            vkGetBufferMemoryRequirements(m_device, out.buf, &mr);
            const uint32_t memType = findMemoryType(mr.memoryTypeBits,
                                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (memType == UINT32_MAX)
                return false;

            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = mr.size;
            mai.memoryTypeIndex = memType;
            if (vkAllocateMemory(m_device, &mai, nullptr, &out.mem) != VK_SUCCESS)
                return false;
            vkBindBufferMemory(m_device, out.buf, out.mem, 0);
            vkMapMemory(m_device, out.mem, 0, size, 0, &out.mapped);
            out.size = size;
            out.offset = 0u;
            return true;
        }

        void destroyBuffer(VkBuf &b) const
        {
            if (b.mapped && b.mem != VK_NULL_HANDLE)
            {
                vkUnmapMemory(m_device, b.mem);
                b.mapped = nullptr;
            }
            if (b.buf != VK_NULL_HANDLE)
            {
                vkDestroyBuffer(m_device, b.buf, nullptr);
                b.buf = VK_NULL_HANDLE;
            }
            if (b.mem != VK_NULL_HANDLE)
            {
                vkFreeMemory(m_device, b.mem, nullptr);
                b.mem = VK_NULL_HANDLE;
            }
            b.size = 0u;
            b.offset = 0u;
        }

        VkDescriptorPool createDrawDescPool() const
        {
            VkDescriptorPoolSize ps[2]{};
            ps[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            ps[0].descriptorCount = 32768;
            ps[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            ps[1].descriptorCount = 64;

            VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            pci.maxSets = 16384;
            pci.poolSizeCount = 2;
            pci.pPoolSizes = ps;

            VkDescriptorPool pool = VK_NULL_HANDLE;
            vkCreateDescriptorPool(m_device, &pci, nullptr, &pool);
            return pool;
        }

        bool createFrameSyncAndBuffers()
        {
            for (uint32_t fi = 0; fi < kMaxFramesInFlight; ++fi)
            {
                VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
                cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
                cpci.queueFamilyIndex = m_graphicsFamily;
                if (vkCreateCommandPool(m_device, &cpci, nullptr, &m_cmdPools[fi]) != VK_SUCCESS)
                    return false;

                VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                cbai.commandPool = m_cmdPools[fi];
                cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                cbai.commandBufferCount = 1;
                if (vkAllocateCommandBuffers(m_device, &cbai, &m_cmdBufs[fi]) != VK_SUCCESS)
                    return false;

                VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
                if (vkCreateSemaphore(m_device, &sci, nullptr, &m_imageAvailSems[fi]) != VK_SUCCESS)
                    return false;

                VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
                fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
                if (vkCreateFence(m_device, &fci, nullptr, &m_inFlightFences[fi]) != VK_SUCCESS)
                    return false;

                m_descPools[fi] = createDrawDescPool();
                if (m_descPools[fi] == VK_NULL_HANDLE)
                    return false;

                if (!createHostBuffer(kVboRingSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, m_vboRings[fi]))
                    return false;
                if (!createHostBuffer(kStagingRingSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, m_stagingRings[fi]))
                    return false;
            }
            if (!createHostBuffer(kReadbackBufSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT, m_readbackBuf))
                return false;
            return true;
        }

        bool createStaticTextures()
        {
            m_activeFi = 0u;
            m_oneShotMode = true;
            beginOneShotRecording();

            m_whiteTex = createImage2D(1u, 1u, VK_FORMAT_R8G8B8A8_UNORM,
                                       VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                       VK_IMAGE_ASPECT_COLOR_BIT);
            const uint32_t whitePx = 0x80FFFFFFu;
            uploadPixelsToImage(m_whiteTex, 1u, 1u, &whitePx, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

            m_clutTex = createImage2D(256u, 1u, VK_FORMAT_R8G8B8A8_UNORM,
                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                      VK_IMAGE_ASPECT_COLOR_BIT);
            transitionTexLayout(m_clutTex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

            submitAndWaitOneShotRecording();
            m_oneShotMode = false;
            return (m_whiteTex.view != VK_NULL_HANDLE && m_clutTex.view != VK_NULL_HANDLE);
        }

        bool createSwapchainResources()
        {
            int fbW = 0, fbH = 0;
            ps2_vk_host::getFramebufferSize(fbW, fbH);
            if (fbW <= 0 || fbH <= 0)
                return true;

            VkSurfaceCapabilitiesKHR caps{};
            vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physDevice, m_surface, &caps);

            VkExtent2D extent{};
            if (caps.currentExtent.width != UINT32_MAX)
                extent = caps.currentExtent;
            else
            {
                extent.width = std::clamp<uint32_t>(static_cast<uint32_t>(fbW), caps.minImageExtent.width, caps.maxImageExtent.width);
                extent.height = std::clamp<uint32_t>(static_cast<uint32_t>(fbH), caps.minImageExtent.height, caps.maxImageExtent.height);
            }
            if (extent.width == 0u || extent.height == 0u)
                return true;

            uint32_t minImg = m_gfxConfig.vsync
                                  ? std::max<uint32_t>(2u, caps.minImageCount)
                                  : std::max<uint32_t>(3u, caps.minImageCount);
            if (caps.maxImageCount > 0u)
                minImg = std::min<uint32_t>(minImg, caps.maxImageCount);
            m_swapMinImageCount = minImg;

            VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
            const bool wantUncapped = !m_gfxConfig.vsync ||
                                      (std::getenv("PS2X_VK_MAILBOX") && std::getenv("PS2X_VK_MAILBOX")[0] == '1');
            if (wantUncapped)
            {
                uint32_t pmCount = 0u;
                vkGetPhysicalDeviceSurfacePresentModesKHR(m_physDevice, m_surface, &pmCount, nullptr);
                std::vector<VkPresentModeKHR> pms(pmCount);
                vkGetPhysicalDeviceSurfacePresentModesKHR(m_physDevice, m_surface, &pmCount, pms.data());
                if (!m_gfxConfig.vsync)
                {
                    for (VkPresentModeKHR m : pms)
                        if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) { presentMode = m; break; }
                }
                if (presentMode == VK_PRESENT_MODE_FIFO_KHR)
                {
                    for (VkPresentModeKHR m : pms)
                        if (m == VK_PRESENT_MODE_MAILBOX_KHR) { presentMode = m; break; }
                }
            }

            VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
            sci.surface = m_surface;
            sci.minImageCount = minImg;
            sci.imageFormat = m_swapFormat;
            sci.imageColorSpace = m_swapColorSpace;
            sci.imageExtent = extent;
            sci.imageArrayLayers = 1;
            sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            uint32_t qfIdx[2] = {m_graphicsFamily, m_presentFamily};
            if (m_graphicsFamily != m_presentFamily)
            {
                sci.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
                sci.queueFamilyIndexCount = 2;
                sci.pQueueFamilyIndices = qfIdx;
            }
            else
            {
                sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
            }
            sci.preTransform = caps.currentTransform;
            sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
            sci.presentMode = presentMode;
            sci.clipped = VK_TRUE;

            if (vkCreateSwapchainKHR(m_device, &sci, nullptr, &m_swapchain) != VK_SUCCESS)
            {
                std::fprintf(stderr, "[GS:VK] vkCreateSwapchainKHR failed\n");
                return false;
            }
            m_swapExtent = extent;

            uint32_t imgCount = 0u;
            vkGetSwapchainImagesKHR(m_device, m_swapchain, &imgCount, nullptr);
            m_swapImages.resize(imgCount);
            vkGetSwapchainImagesKHR(m_device, m_swapchain, &imgCount, m_swapImages.data());

            m_swapViews.resize(imgCount, VK_NULL_HANDLE);
            m_swapFramebuffers.resize(imgCount, VK_NULL_HANDLE);
            m_renderFinishedSems.resize(imgCount, VK_NULL_HANDLE);

            for (uint32_t i = 0; i < imgCount; ++i)
            {
                VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                ivci.image = m_swapImages[i];
                ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
                ivci.format = m_swapFormat;
                ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                if (vkCreateImageView(m_device, &ivci, nullptr, &m_swapViews[i]) != VK_SUCCESS)
                    return false;

                VkFramebufferCreateInfo fbci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
                fbci.renderPass = m_rpSwapchain;
                fbci.attachmentCount = 1;
                fbci.pAttachments = &m_swapViews[i];
                fbci.width = m_swapExtent.width;
                fbci.height = m_swapExtent.height;
                fbci.layers = 1;
                if (vkCreateFramebuffer(m_device, &fbci, nullptr, &m_swapFramebuffers[i]) != VK_SUCCESS)
                    return false;

                VkSemaphoreCreateInfo smci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
                if (vkCreateSemaphore(m_device, &smci, nullptr, &m_renderFinishedSems[i]) != VK_SUCCESS)
                    return false;
            }
            return true;
        }

        void destroySwapchainResources()
        {
            for (VkSemaphore s : m_renderFinishedSems)
                if (s != VK_NULL_HANDLE) vkDestroySemaphore(m_device, s, nullptr);
            m_renderFinishedSems.clear();
            for (VkFramebuffer fb : m_swapFramebuffers)
                if (fb != VK_NULL_HANDLE) vkDestroyFramebuffer(m_device, fb, nullptr);
            m_swapFramebuffers.clear();
            for (VkImageView v : m_swapViews)
                if (v != VK_NULL_HANDLE) vkDestroyImageView(m_device, v, nullptr);
            m_swapViews.clear();
            m_swapImages.clear();
            if (m_swapchain != VK_NULL_HANDLE)
            {
                vkDestroySwapchainKHR(m_device, m_swapchain, nullptr);
                m_swapchain = VK_NULL_HANDLE;
            }
        }

        bool recreateSwapchain()
        {
            int fbW = 0, fbH = 0;
            ps2_vk_host::getFramebufferSize(fbW, fbH);
            if (fbW <= 0 || fbH <= 0)
                return true;

            vkDeviceWaitIdle(m_device);
            destroySwapchainResources();
            if (!createSwapchainResources())
                return false;
#if defined(PS2X_ENABLE_DEBUG_UI)
            if (m_imguiReady && !m_swapImages.empty())
            {
                ImGui_ImplVulkan_SetMinImageCount(m_swapMinImageCount);
            }
#endif
            return true;
        }

#if defined(PS2X_ENABLE_DEBUG_UI)
        bool initImGuiVulkan()
        {
            VkDescriptorPoolSize poolSizes[] = {
                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 128},
            };
            VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            pci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
            pci.maxSets = 128;
            pci.poolSizeCount = 1;
            pci.pPoolSizes = poolSizes;
            if (vkCreateDescriptorPool(m_device, &pci, nullptr, &m_imguiDescPool) != VK_SUCCESS)
                return false;

            IMGUI_CHECKVERSION();
            ImGui::CreateContext();
            ImGui::StyleColorsDark();
            {
                ImGuiIO &io = ImGui::GetIO();
                io.Fonts->AddFontDefault();
                ImFontConfig cfg{};
                cfg.OversampleH = 3;
                cfg.OversampleV = 2;
                cfg.PixelSnapH = false;
                static constexpr const char *kFontPaths[] = {
                    "C:\\Windows\\Fonts\\bahnschrift.ttf",
                    "C:\\Windows\\Fonts\\segoeuib.ttf",
                    "C:\\Windows\\Fonts\\arialbd.ttf"
                };
                for (const char *fp : kFontPaths)
                {
                    if (FILE *f = std::fopen(fp, "rb"))
                    {
                        std::fclose(f);
                        m_uiFont = io.Fonts->AddFontFromFileTTF(fp, 32.0f, &cfg);
                        if (m_uiFont)
                            break;
                    }
                }
                if (m_uiFont)
                {
                    // Merge Japanese glyphs only if pc_settings.ini selects Japanese (zero startup cost otherwise)
                    bool wantJp = false;
                    if (FILE *sf = std::fopen("pc_settings.ini", "rb"))
                    {
                        char buf[256]{};
                        while (std::fgets(buf, sizeof(buf), sf))
                        {
                            if (std::strncmp(buf, "game_lang=ja", 12) == 0)
                            {
                                wantJp = true;
                                break;
                            }
                        }
                        std::fclose(sf);
                    }
                    if (wantJp)
                    {
                        static constexpr const char *kJpFonts[] = {
                            "C:\\Windows\\Fonts\\YuGothM.ttc",
                            "C:\\Windows\\Fonts\\meiryo.ttc",
                            "C:\\Windows\\Fonts\\msgothic.ttc"
                        };
                        ImFontConfig jpCfg{};
                        jpCfg.MergeMode = true;
                        jpCfg.OversampleH = 2;
                        jpCfg.OversampleV = 1;
                        for (const char *jfp : kJpFonts)
                        {
                            if (FILE *jf = std::fopen(jfp, "rb"))
                            {
                                std::fclose(jf);
                                io.Fonts->AddFontFromFileTTF(jfp, 28.0f, &jpCfg, io.Fonts->GetGlyphRangesJapanese());
                                break;
                            }
                        }
                    }
                }
            }

            if (!ImGui_ImplGlfw_InitForVulkan(m_window, true))
                return false;

            ImGui_ImplVulkan_InitInfo initInfo{};
            initInfo.ApiVersion = VK_API_VERSION_1_1;
            initInfo.Instance = m_instance;
            initInfo.PhysicalDevice = m_physDevice;
            initInfo.Device = m_device;
            initInfo.QueueFamily = m_graphicsFamily;
            initInfo.Queue = m_graphicsQueue;
            initInfo.DescriptorPool = m_imguiDescPool;
            initInfo.MinImageCount = std::max<uint32_t>(2u, m_swapMinImageCount);
            initInfo.ImageCount = std::max<uint32_t>(2u, static_cast<uint32_t>(m_swapImages.size()));
            initInfo.PipelineCache = m_pipeCache;
            initInfo.PipelineInfoMain.RenderPass = m_rpSwapchain;
            initInfo.PipelineInfoMain.Subpass = 0;
            initInfo.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;

            if (!ImGui_ImplVulkan_Init(&initInfo))
                return false;

            m_imguiReady = true;
            return true;
        }
#endif

        // =========================================================================
        // Vulkan Command, Image, Staging & Descriptor Helpers
        // =========================================================================

        void beginOneShotRecording()
        {
            if (m_activeCmd != VK_NULL_HANDLE)
                return;
            m_oneShotMode = true;
            vkWaitForFences(m_device, 1, &m_inFlightFences[m_activeFi], VK_TRUE, UINT64_MAX);
            flushTrash(m_activeFi);
            vkResetCommandPool(m_device, m_cmdPools[m_activeFi], 0);
            m_vboRings[m_activeFi].offset = 0u;
            m_stagingRings[m_activeFi].offset = 0u;
            m_activeCmd = m_cmdBufs[m_activeFi];
            m_rpActive = false;
            m_rpCurColor = VK_NULL_HANDLE;
            m_rpCurDepth = VK_NULL_HANDLE;
            m_rpStateValid = false;
            m_rpBoundPipe = VK_NULL_HANDLE;
            m_rpBoundDesc = VK_NULL_HANDLE;
            m_rpBoundVbo = VK_NULL_HANDLE;

            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(m_activeCmd, &bi);
        }

        void submitAndWaitOneShotRecording()
        {
            if (m_activeCmd == VK_NULL_HANDLE)
                return;
            endActiveRenderPass();
            vkEndCommandBuffer(m_activeCmd);

            vkResetFences(m_device, 1, &m_inFlightFences[m_activeFi]);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &m_activeCmd;
            vkQueueSubmit(m_graphicsQueue, 1, &si, m_inFlightFences[m_activeFi]);
            vkWaitForFences(m_device, 1, &m_inFlightFences[m_activeFi], VK_TRUE, UINT64_MAX);
            flushTrash(m_activeFi);

            m_activeCmd = VK_NULL_HANDLE;
            m_oneShotMode = false;
        }

        void endRecordingAndSubmitIdle()
        {
            if (m_activeCmd == VK_NULL_HANDLE)
                return;
            endActiveRenderPass();
            vkEndCommandBuffer(m_activeCmd);
            vkResetFences(m_device, 1, &m_inFlightFences[m_activeFi]);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &m_activeCmd;
            vkQueueSubmit(m_graphicsQueue, 1, &si, m_inFlightFences[m_activeFi]);
            vkWaitForFences(m_device, 1, &m_inFlightFences[m_activeFi], VK_TRUE, UINT64_MAX);
            m_activeCmd = VK_NULL_HANDLE;
        }

        void flushMidFrameCmdAndRebegin()
        {
            if (m_activeCmd == VK_NULL_HANDLE)
                return;
            endActiveRenderPass();
            vkEndCommandBuffer(m_activeCmd);
            vkResetFences(m_device, 1, &m_inFlightFences[m_activeFi]);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &m_activeCmd;
            vkQueueSubmit(m_graphicsQueue, 1, &si, m_inFlightFences[m_activeFi]);
            vkWaitForFences(m_device, 1, &m_inFlightFences[m_activeFi], VK_TRUE, UINT64_MAX);
            flushTrash(m_activeFi);

            vkResetCommandPool(m_device, m_cmdPools[m_activeFi], 0);
            m_vboRings[m_activeFi].offset = 0u;
            m_stagingRings[m_activeFi].offset = 0u;
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(m_activeCmd, &bi);
        }

        void flushTrash(uint32_t fi)
        {
            for (const TrashItem &t : m_trash[fi])
            {
                if (t.fb != VK_NULL_HANDLE) vkDestroyFramebuffer(m_device, t.fb, nullptr);
                if (t.view != VK_NULL_HANDLE) vkDestroyImageView(m_device, t.view, nullptr);
                if (t.img != VK_NULL_HANDLE) vkDestroyImage(m_device, t.img, nullptr);
                if (t.mem != VK_NULL_HANDLE) vkFreeMemory(m_device, t.mem, nullptr);
            }
            m_trash[fi].clear();

            for (VkTex &rt : m_recycleTrash[fi])
            {
                if (rt.img == VK_NULL_HANDLE)
                    continue;
                if (m_freeTexPoolTotal < 512u && rt.slabBacked)
                {
                    const uint32_t poolKey = (rt.w << 16) | (rt.h & 0xFFFFu);
                    m_freeTexPool[poolKey].push_back(rt);
                    ++m_freeTexPoolTotal;
                }
                else
                {
                    destroyGpuTex(rt);
                }
            }
            m_recycleTrash[fi].clear();
        }

        void recyclePooledTex(VkTex &t)
        {
            if (t.img == VK_NULL_HANDLE)
                return;
            if (t.slabBacked)
            {
                m_recycleTrash[m_activeFi].push_back(t);
                t = {};
            }
            else
            {
                retireGpuTex(t);
            }
        }

        void destroyFreeTexPoolAndSlabs()
        {
            for (uint32_t fi = 0; fi < kMaxFramesInFlight; ++fi)
            {
                for (VkTex &rt : m_recycleTrash[fi])
                    destroyGpuTex(rt);
                m_recycleTrash[fi].clear();
            }
            for (auto &kv : m_freeTexPool)
            {
                for (VkTex &t : kv.second)
                    destroyGpuTex(t);
            }
            m_freeTexPool.clear();
            m_freeTexPoolTotal = 0u;
            for (MemSlab &s : m_texSlabs)
            {
                if (s.mem != VK_NULL_HANDLE)
                    vkFreeMemory(m_device, s.mem, nullptr);
            }
            m_texSlabs.clear();
        }

        VkTex createPooledTexture(uint32_t w, uint32_t h)
        {
            const uint32_t poolKey = (w << 16) | (h & 0xFFFFu);
            auto pit = m_freeTexPool.find(poolKey);
            if (pit != m_freeTexPool.end() && !pit->second.empty())
            {
                VkTex t = pit->second.back();
                pit->second.pop_back();
                if (m_freeTexPoolTotal > 0u)
                    --m_freeTexPoolTotal;
                return t;
            }

            VkTex t{};
            t.w = w;
            t.h = h;
            t.format = VK_FORMAT_R8G8B8A8_UNORM;
            t.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
            t.layout = VK_IMAGE_LAYOUT_UNDEFINED;
            t.slabBacked = true;

            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = VK_FORMAT_R8G8B8A8_UNORM;
            ici.extent = {w, h, 1};
            ici.mipLevels = 1;
            ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vkCreateImage(m_device, &ici, nullptr, &t.img) != VK_SUCCESS)
                return {};

            VkMemoryRequirements mr{};
            vkGetImageMemoryRequirements(m_device, t.img, &mr);
            const uint32_t memType = findMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (memType == UINT32_MAX)
            {
                vkDestroyImage(m_device, t.img, nullptr);
                return {};
            }

            const VkDeviceSize align = std::max<VkDeviceSize>(mr.alignment, 256ull);
            MemSlab *chosen = nullptr;
            VkDeviceSize bindOff = 0u;
            for (MemSlab &s : m_texSlabs)
            {
                if (s.memType != memType)
                    continue;
                const VkDeviceSize aligned = (s.used + align - 1ull) & ~(align - 1ull);
                if (aligned + mr.size <= s.size)
                {
                    chosen = &s;
                    bindOff = aligned;
                    break;
                }
            }
            if (!chosen)
            {
                constexpr VkDeviceSize kSlabSize = 16ull * 1024ull * 1024ull;
                const VkDeviceSize allocSz = std::max<VkDeviceSize>(kSlabSize, mr.size);
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                mai.allocationSize = allocSz;
                mai.memoryTypeIndex = memType;
                MemSlab slab{};
                slab.memType = memType;
                slab.size = allocSz;
                slab.used = 0u;
                if (vkAllocateMemory(m_device, &mai, nullptr, &slab.mem) != VK_SUCCESS)
                {
                    vkDestroyImage(m_device, t.img, nullptr);
                    return {};
                }
                m_texSlabs.push_back(slab);
                chosen = &m_texSlabs.back();
                bindOff = 0u;
            }

            vkBindImageMemory(m_device, t.img, chosen->mem, bindOff);
            chosen->used = bindOff + mr.size;
            t.mem = VK_NULL_HANDLE; // owned by slab

            VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            ivci.image = t.img;
            ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
            ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            if (vkCreateImageView(m_device, &ivci, nullptr, &t.view) != VK_SUCCESS)
            {
                vkDestroyImage(m_device, t.img, nullptr);
                return {};
            }
            return t;
        }

        void retireGpuTex(VkTex &t)
        {
            if (t.img == VK_NULL_HANDLE && t.view == VK_NULL_HANDLE && t.mem == VK_NULL_HANDLE)
                return;
            if (m_scratchValid && m_scratchRtImg == t.img)
                m_scratchValid = false;
            if (m_scratchAlphaValid && m_scratchAlphaRtImg == t.img)
                m_scratchAlphaValid = false;
            if (t.view != VK_NULL_HANDLE)
            {
                for (auto it = m_offscreenFbs.begin(); it != m_offscreenFbs.end();)
                {
                    if (it->first.color == t.view || it->first.depth == t.view)
                    {
                        m_trash[m_activeFi].push_back({VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, it->second});
                        it = m_offscreenFbs.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
            }
            m_trash[m_activeFi].push_back({t.img, t.view, t.slabBacked ? VK_NULL_HANDLE : t.mem, VK_NULL_HANDLE});
            t = {};
        }

        void destroyGpuTex(VkTex &t)
        {
            if (t.view != VK_NULL_HANDLE)
            {
                for (auto it = m_offscreenFbs.begin(); it != m_offscreenFbs.end();)
                {
                    if (it->first.color == t.view || it->first.depth == t.view)
                    {
                        vkDestroyFramebuffer(m_device, it->second, nullptr);
                        it = m_offscreenFbs.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
                vkDestroyImageView(m_device, t.view, nullptr);
            }
            if (t.img != VK_NULL_HANDLE) vkDestroyImage(m_device, t.img, nullptr);
            if (!t.slabBacked && t.mem != VK_NULL_HANDLE) vkFreeMemory(m_device, t.mem, nullptr);
            t = {};
        }

        void destroyScaledTargetsOnly()
        {
            m_scratchValid = false;
            m_scratchAlphaValid = false;
            for (auto &kv : m_offscreenFbs)
                if (kv.second != VK_NULL_HANDLE) vkDestroyFramebuffer(m_device, kv.second, nullptr);
            m_offscreenFbs.clear();
            for (auto &kv : m_renderTargets)
                destroyGpuTex(kv.second.tex);
            m_renderTargets.clear();
            for (auto &kv : m_depthTargets)
                destroyGpuTex(kv.second.tex);
            m_depthTargets.clear();
            for (auto &kv : m_gpuL2l)
            {
                destroyGpuTex(kv.second.srcTex);
                destroyGpuTex(kv.second.resolvedTex);
            }
            m_gpuL2l.clear();
            destroyGpuTex(m_scratchTex);
            destroyGpuTex(m_subRtTex);
        }

        void destroyCachedTexturesAndTargets()
        {
            m_scratchValid = false;
            m_scratchAlphaValid = false;
            for (auto &kv : m_offscreenFbs)
                if (kv.second != VK_NULL_HANDLE) vkDestroyFramebuffer(m_device, kv.second, nullptr);
            m_offscreenFbs.clear();
            for (auto &kv : m_renderTargets)
                destroyGpuTex(kv.second.tex);
            m_renderTargets.clear();
            for (auto &kv : m_depthTargets)
                destroyGpuTex(kv.second.tex);
            m_depthTargets.clear();
            for (auto &kv : m_texCache)
                destroyGpuTex(kv.second.tex);
            m_texCache.clear();
            for (auto &kv : m_texByHash)
                destroyGpuTex(kv.second.tex);
            m_texByHash.clear();
            for (auto &kv : m_gpuL2l)
            {
                destroyGpuTex(kv.second.srcTex);
                destroyGpuTex(kv.second.resolvedTex);
            }
            m_gpuL2l.clear();
            m_uploadSlots.clear();
            for (size_t i = 1; i < m_kbmPromptTex.size(); ++i)
                destroyGpuTex(m_kbmPromptTex[i]);
            m_kbmPromptStateHash.fill(0u);
            destroyFreeTexPoolAndSlabs();
        }

        VkTex createImage2D(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect) const
        {
            VkTex t{};
            t.w = w;
            t.h = h;
            t.format = fmt;
            t.aspect = aspect;
            t.layout = VK_IMAGE_LAYOUT_UNDEFINED;

            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = fmt;
            ici.extent = {w, h, 1};
            ici.mipLevels = 1;
            ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = usage;
            ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vkCreateImage(m_device, &ici, nullptr, &t.img) != VK_SUCCESS)
                return {};

            VkMemoryRequirements mr{};
            vkGetImageMemoryRequirements(m_device, t.img, &mr);
            const uint32_t memType = findMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = mr.size;
            mai.memoryTypeIndex = memType;
            if (vkAllocateMemory(m_device, &mai, nullptr, &t.mem) != VK_SUCCESS)
            {
                vkDestroyImage(m_device, t.img, nullptr);
                return {};
            }
            vkBindImageMemory(m_device, t.img, t.mem, 0);

            VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            ivci.image = t.img;
            ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ivci.format = fmt;
            ivci.subresourceRange = {aspect, 0, 1, 0, 1};
            if (vkCreateImageView(m_device, &ivci, nullptr, &t.view) != VK_SUCCESS)
            {
                vkFreeMemory(m_device, t.mem, nullptr);
                vkDestroyImage(m_device, t.img, nullptr);
                return {};
            }
            return t;
        }

        void transitionTexLayout(VkTex &tex, VkImageLayout newLayout)
        {
            if (tex.img == VK_NULL_HANDLE || tex.layout == newLayout)
                return;
            endActiveRenderPass();

            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.oldLayout = tex.layout;
            b.newLayout = newLayout;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = tex.img;
            b.subresourceRange = {tex.aspect, 0, 1, 0, 1};

            auto stageAccessFor = [](VkImageLayout lay, VkPipelineStageFlags &st, VkAccessFlags &acc) {
                switch (lay)
                {
                case VK_IMAGE_LAYOUT_UNDEFINED:
                    st = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT; acc = 0; break;
                case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
                    st = VK_PIPELINE_STAGE_TRANSFER_BIT; acc = VK_ACCESS_TRANSFER_WRITE_BIT; break;
                case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
                    st = VK_PIPELINE_STAGE_TRANSFER_BIT; acc = VK_ACCESS_TRANSFER_READ_BIT; break;
                case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
                    st = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                    acc = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; break;
                case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
                    st = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                    acc = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT; break;
                case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
                    st = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT; acc = VK_ACCESS_SHADER_READ_BIT; break;
                default:
                    st = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                    acc = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT; break;
                }
            };
            VkPipelineStageFlags srcStage = 0, dstStage = 0;
            stageAccessFor(tex.layout, srcStage, b.srcAccessMask);
            stageAccessFor(newLayout, dstStage, b.dstAccessMask);

            vkCmdPipelineBarrier(m_activeCmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
            tex.layout = newLayout;
        }

        void endActiveRenderPass()
        {
            if (m_rpActive && m_activeCmd != VK_NULL_HANDLE)
            {
                vkCmdEndRenderPass(m_activeCmd);
                m_rpActive = false;
                m_rpCurColor = VK_NULL_HANDLE;
                m_rpCurDepth = VK_NULL_HANDLE;
                m_rpStateValid = false;
                m_rpBoundPipe = VK_NULL_HANDLE;
                m_rpBoundDesc = VK_NULL_HANDLE;
                m_rpBoundVbo = VK_NULL_HANDLE;
            }
        }

        VkFramebuffer getOrCreateOffscreenFb(VkImageView colorView, VkImageView depthView, uint32_t w, uint32_t h)
        {
            const FbKey key{colorView, depthView};
            auto it = m_offscreenFbs.find(key);
            if (it != m_offscreenFbs.end())
                return it->second;

            VkImageView atts[2] = {colorView, depthView};
            VkFramebufferCreateInfo fbci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            fbci.renderPass = (depthView != VK_NULL_HANDLE) ? m_rpColorDepth : m_rpColorOnly;
            fbci.attachmentCount = (depthView != VK_NULL_HANDLE) ? 2u : 1u;
            fbci.pAttachments = atts;
            fbci.width = w;
            fbci.height = h;
            fbci.layers = 1;
            VkFramebuffer fb = VK_NULL_HANDLE;
            vkCreateFramebuffer(m_device, &fbci, nullptr, &fb);
            m_offscreenFbs.emplace(key, fb);
            return fb;
        }

        void ensureRenderPassColorDepth(RenderTarget &rt, DepthTarget &dt)
        {
            if (m_rpActive && m_rpCurColor == rt.tex.img && m_rpCurDepth == dt.tex.img)
                return;
            endActiveRenderPass();
            transitionTexLayout(rt.tex, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            transitionTexLayout(dt.tex, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

            VkFramebuffer fb = getOrCreateOffscreenFb(rt.tex.view, dt.tex.view, rt.tex.w, rt.tex.h);
            VkRenderPassBeginInfo rpbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            rpbi.renderPass = m_rpColorDepth;
            rpbi.framebuffer = fb;
            rpbi.renderArea.offset = {0, 0};
            rpbi.renderArea.extent = {rt.tex.w, rt.tex.h};
            vkCmdBeginRenderPass(m_activeCmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

            m_rpActive = true;
            m_rpCurColor = rt.tex.img;
            m_rpCurDepth = dt.tex.img;
        }

        void ensureRenderPassColorOnly(VkTex &tex)
        {
            if (m_rpActive && m_rpCurColor == tex.img && m_rpCurDepth == VK_NULL_HANDLE)
                return;
            endActiveRenderPass();
            transitionTexLayout(tex, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

            VkFramebuffer fb = getOrCreateOffscreenFb(tex.view, VK_NULL_HANDLE, tex.w, tex.h);
            VkRenderPassBeginInfo rpbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            rpbi.renderPass = m_rpColorOnly;
            rpbi.framebuffer = fb;
            rpbi.renderArea.offset = {0, 0};
            rpbi.renderArea.extent = {tex.w, tex.h};
            vkCmdBeginRenderPass(m_activeCmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

            m_rpActive = true;
            m_rpCurColor = tex.img;
            m_rpCurDepth = VK_NULL_HANDLE;
        }

        void blitTexRegion(VkTex &src, int32_t sx0, int32_t sy0, int32_t sx1, int32_t sy1,
                           VkTex &dst, int32_t dx0, int32_t dy0, int32_t dx1, int32_t dy1, VkFilter filter)
        {
            endActiveRenderPass();
            transitionTexLayout(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            transitionTexLayout(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

            VkImageBlit bl{};
            bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bl.srcOffsets[0] = {sx0, sy0, 0};
            bl.srcOffsets[1] = {sx1, sy1, 1};
            bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bl.dstOffsets[0] = {dx0, dy0, 0};
            bl.dstOffsets[1] = {dx1, dy1, 1};
            vkCmdBlitImage(m_activeCmd, src.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dst.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, filter);
        }

        void uploadPixelsToImage(VkTex &tex, uint32_t w, uint32_t h, const void *rgbaPixels, VkImageLayout finalLayout)
        {
            if (!rgbaPixels || w == 0u || h == 0u)
                return;
            endActiveRenderPass();
            const VkDeviceSize byteSize = static_cast<VkDeviceSize>(w) * h * 4u;
            VkBuf &ring = m_stagingRings[m_activeFi];
            VkDeviceSize aligned = (ring.offset + 15ull) & ~15ull;
            if (aligned + byteSize > ring.size)
            {
                flushMidFrameCmdAndRebegin();
                aligned = 0ull;
            }
            if (byteSize > ring.size)
                return;

            std::memcpy(static_cast<uint8_t *>(ring.mapped) + aligned, rgbaPixels, static_cast<size_t>(byteSize));
            ring.offset = aligned + byteSize;

            transitionTexLayout(tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy bic{};
            bic.bufferOffset = aligned;
            bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bic.imageExtent = {w, h, 1};
            vkCmdCopyBufferToImage(m_activeCmd, ring.buf, tex.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
            transitionTexLayout(tex, finalLayout);
        }

        VkDeviceSize pushVertices(const GpuVertex *verts, size_t count)
        {
            const VkDeviceSize bytes = static_cast<VkDeviceSize>(count * sizeof(GpuVertex));
            VkBuf &ring = m_vboRings[m_activeFi];
            VkDeviceSize aligned = ring.offset;
            if (aligned + bytes > ring.size)
            {
                flushMidFrameCmdAndRebegin();
                aligned = 0ull;
            }
            std::memcpy(static_cast<uint8_t *>(ring.mapped) + aligned, verts, static_cast<size_t>(bytes));
            ring.offset = aligned + bytes;
            return aligned;
        }

        VkDescriptorSet allocDescSet(VkImageView v0, VkSampler s0, VkImageView v1, VkSampler s1)
        {
            const DescKey dkey{v0, s0, v1, s1};
            auto &cache = m_frameDescCache[m_activeFi];
            auto cit = cache.find(dkey);
            if (cit != cache.end())
                return cit->second;

            VkDescriptorSetLayout lay = m_dsLayout2Tex;
            VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dsai.descriptorPool = m_descPools[m_activeFi];
            dsai.descriptorSetCount = 1;
            dsai.pSetLayouts = &lay;

            VkDescriptorSet ds = VK_NULL_HANDLE;
            if (vkAllocateDescriptorSets(m_device, &dsai, &ds) != VK_SUCCESS)
            {
                VkDescriptorPool extra = createDrawDescPool();
                m_overflowPools[m_activeFi].push_back(extra);
                dsai.descriptorPool = extra;
                if (vkAllocateDescriptorSets(m_device, &dsai, &ds) != VK_SUCCESS)
                    return VK_NULL_HANDLE;
            }

            VkDescriptorImageInfo imgs[2]{};
            imgs[0] = {s0, v0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            imgs[1] = {s1, v1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

            VkWriteDescriptorSet ws[2]{};
            ws[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            ws[0].dstSet = ds;
            ws[0].dstBinding = 0;
            ws[0].descriptorCount = 1;
            ws[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            ws[0].pImageInfo = &imgs[0];
            ws[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            ws[1].dstSet = ds;
            ws[1].dstBinding = 1;
            ws[1].descriptorCount = 1;
            ws[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            ws[1].pImageInfo = &imgs[1];
            vkUpdateDescriptorSets(m_device, 2, ws, 0, nullptr);
            cache.emplace(dkey, ds);
            return ds;
        }

        // =========================================================================
        // RT, DT, Scratch, Texture Cache & Transfer Implementations
        // =========================================================================

        VkTex createColorTexture(uint32_t w, uint32_t h) const
        {
            return createImage2D(w, h, VK_FORMAT_R8G8B8A8_UNORM,
                                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                 VK_IMAGE_ASPECT_COLOR_BIT);
        }

        void clearColorTextureZero(VkTex &tex)
        {
            endActiveRenderPass();
            transitionTexLayout(tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue cv{};
            VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(m_activeCmd, tex.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rng);
            transitionTexLayout(tex, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        }

        void ensureScratchTexture(uint32_t w, uint32_t h)
        {
            if (m_scratchTex.img != VK_NULL_HANDLE && m_scratchTex.w == w && m_scratchTex.h == h)
                return;
            m_scratchValid = false;
            m_scratchAlphaValid = false;
            retireGpuTex(m_scratchTex);
            m_scratchTex = createColorTexture(w, h);
            transitionTexLayout(m_scratchTex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }

        inline uint32_t scaleX(uint32_t v) const noexcept
        {
            return std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(static_cast<double>(v) * m_scaleX)));
        }
        inline uint32_t scaleY(uint32_t v) const noexcept
        {
            return std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(static_cast<double>(v) * m_scaleY)));
        }
        inline uint32_t scaleX0(uint32_t v) const noexcept
        {
            return static_cast<uint32_t>(std::lround(static_cast<double>(v) * m_scaleX));
        }
        inline uint32_t scaleY0(uint32_t v) const noexcept
        {
            return static_cast<uint32_t>(std::lround(static_cast<double>(v) * m_scaleY));
        }

        void ensureScratchSnapshot(RenderTarget &rt, int32_t rx0, int32_t ry0, int32_t rx1, int32_t ry1)
        {
            const uint32_t sw = rt.tex.w;
            const uint32_t sh = rt.tex.h;
            rx0 = std::clamp<int32_t>(rx0, 0, static_cast<int32_t>(sw));
            ry0 = std::clamp<int32_t>(ry0, 0, static_cast<int32_t>(sh));
            rx1 = std::clamp<int32_t>(rx1, 0, static_cast<int32_t>(sw));
            ry1 = std::clamp<int32_t>(ry1, 0, static_cast<int32_t>(sh));
            if (rx1 <= rx0 || ry1 <= ry0)
            {
                rx0 = 0; ry0 = 0;
                rx1 = static_cast<int32_t>(sw);
                ry1 = static_cast<int32_t>(sh);
            }
            ensureScratchTexture(sw, sh);
            if (m_scratchValid && m_scratchRtImg == rt.tex.img &&
                rx0 >= m_scratchX0 && ry0 >= m_scratchY0 &&
                rx1 <= m_scratchX1 && ry1 <= m_scratchY1)
            {
                return;
            }
            blitTexRegion(rt.tex, rx0, ry0, rx1, ry1,
                          m_scratchTex, rx0, ry0, rx1, ry1,
                          VK_FILTER_NEAREST);
            m_scratchValid = true;
            m_scratchRtImg = rt.tex.img;
            m_scratchX0 = rx0;
            m_scratchY0 = ry0;
            m_scratchX1 = rx1;
            m_scratchY1 = ry1;
            m_scratchAlphaValid = (rx0 == 0 && ry0 == 0 &&
                                   rx1 == static_cast<int32_t>(sw) && ry1 == static_cast<int32_t>(sh));
            m_scratchAlphaRtImg = rt.tex.img;
            m_scratchAlphaDirtyMask = 0u;
        }

        void invalidateScratchIfOverlaps(VkImage rtImg, int32_t wx0, int32_t wy0, int32_t wx1, int32_t wy1)
        {
            if (!m_scratchValid || m_scratchRtImg != rtImg)
                return;
            if (wx1 > m_scratchX0 && wx0 < m_scratchX1 && wy1 > m_scratchY0 && wy0 < m_scratchY1)
                m_scratchValid = false;
        }

        void ensureSubRtTexture(uint32_t w, uint32_t h)
        {
            if (m_subRtTex.img != VK_NULL_HANDLE && m_subRtTex.w == w && m_subRtTex.h == h)
                return;
            retireGpuTex(m_subRtTex);
            m_subRtTex = createColorTexture(w, h);
            transitionTexLayout(m_subRtTex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }

        RenderTarget &getOrCreateRenderTarget(uint32_t fbpBlock, uint32_t reqW, uint32_t reqH, uint8_t psm)
        {
            reqW = std::max<uint32_t>(64u, std::min<uint32_t>(reqW, 1024u));
            const uint32_t reqFbw = std::max<uint32_t>(1u, reqW / 64u);
            const uint32_t allocH = (reqW <= 256u && reqH <= 256u) ? 256u : std::max<uint32_t>(reqH, 512u);
            const uint32_t pageH = (reqW <= 256u && reqH <= 256u) ? 256u : std::min<uint32_t>(allocH, 448u);

            auto it = m_renderTargets.find(fbpBlock);
            if (it != m_renderTargets.end())
            {
                RenderTarget &rt = it->second;
                if (rt.fbw == reqFbw && rt.width == reqW && rt.height >= allocH)
                {
                    if (rt.psm != psm)
                    {
                        rt.psm = psm;
                        computePageBounds(fbpBlock, reqFbw, psm, pageH, rt.startPage, rt.endPage);
                    }
                    return rt;
                }
                const uint32_t newW = reqW;
                const uint32_t newH = (rt.fbw == reqFbw) ? std::max(rt.height, allocH) : allocH;
                VkTex newTex = createColorTexture(scaleX(newW), scaleY(newH));
                clearColorTextureZero(newTex);
                if (rt.fbw == reqFbw)
                {
                    const int32_t copyW = static_cast<int32_t>(std::min(rt.tex.w, newTex.w));
                    const int32_t copyH = static_cast<int32_t>(std::min(rt.tex.h, newTex.h));
                    blitTexRegion(rt.tex, 0, 0, copyW, copyH,
                                  newTex, 0, 0, copyW, copyH,
                                  VK_FILTER_NEAREST);
                    transitionTexLayout(newTex, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                }
                else
                {
                    rt.lastGpuWriteSeq = 0u;
                    rt.lastCpuSyncSeq = 0u;
                }
                retireGpuTex(rt.tex);
                rt.tex = newTex;
                rt.fbw = reqFbw;
                rt.width = newW;
                rt.height = newH;
                rt.psm = psm;
                computePageBounds(fbpBlock, reqFbw, psm, pageH, rt.startPage, rt.endPage);
                return rt;
            }

            RenderTarget rt{};
            rt.fbpBlock = fbpBlock;
            rt.fbw = reqFbw;
            rt.width = reqW;
            rt.height = allocH;
            rt.psm = psm;
            rt.tex = createColorTexture(scaleX(reqW), scaleY(allocH));
            computePageBounds(fbpBlock, reqFbw, psm, pageH, rt.startPage, rt.endPage);
            clearColorTextureZero(rt.tex);

            auto res = m_renderTargets.emplace(fbpBlock, rt);
            return res.first->second;
        }

        DepthTarget &getOrCreateDepthTarget(uint32_t zbpBlock, uint32_t reqW, uint32_t reqH)
        {
            const uint64_t key = (static_cast<uint64_t>(zbpBlock) << 32) | (static_cast<uint64_t>(reqW) << 16) | reqH;
            auto it = m_depthTargets.find(key);
            if (it != m_depthTargets.end())
            {
                return it->second;
            }

            DepthTarget dt{};
            dt.zbpBlock = zbpBlock;
            dt.width = reqW;
            dt.height = reqH;
            dt.tex = createImage2D(scaleX(reqW), scaleY(reqH), VK_FORMAT_D32_SFLOAT,
                                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                   VK_IMAGE_ASPECT_DEPTH_BIT);
            endActiveRenderPass();
            transitionTexLayout(dt.tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearDepthStencilValue dsv{0.0f, 0};
            VkImageSubresourceRange rng{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
            vkCmdClearDepthStencilImage(m_activeCmd, dt.tex.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dsv, 1, &rng);
            transitionTexLayout(dt.tex, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

            auto res = m_depthTargets.emplace(key, dt);
            return res.first->second;
        }

        void markRtPagesWritten(const RenderTarget &rt, uint32_t minY, uint32_t maxY, uint64_t seq)
        {
            const uint32_t fbw = std::max<uint32_t>(rt.fbw, 1u);
            const uint32_t pageH = (rt.psm == GS_PSM_CT16 || rt.psm == GS_PSM_CT16S) ? 64u : 32u;
            const uint32_t clampedMaxY = std::min<uint32_t>(maxY, rt.height);
            if (clampedMaxY <= minY)
                return;
            const uint32_t row0 = minY / pageH;
            const uint32_t row1 = (clampedMaxY - 1u) / pageH;
            const uint32_t wsp = rt.startPage + row0 * fbw;
            const uint32_t wep = rt.startPage + (row1 + 1u) * fbw - 1u;
            for (uint32_t p = wsp; p <= wep && p < 512u; ++p)
            {
                m_vkPageRtOwner[p] = rt.fbpBlock;
                m_vkPageRtSeq[p] = seq;
            }
        }

        bool isRtLiveOnPages(const RenderTarget &rt, uint32_t sp, uint32_t ep, bool exactBase = false) const
        {
            if (sp >= 512u || rt.lastGpuWriteSeq == 0u)
                return false;
            if (exactBase)
            {
                uint64_t maxRtSeq = 0u;
                for (uint32_t p = sp; p <= ep && p < 512u; ++p)
                {
                    if (m_vkPageRtOwner[p] == rt.fbpBlock && m_vkPageRtSeq[p] > maxRtSeq)
                        maxRtSeq = m_vkPageRtSeq[p];
                }
                if (maxRtSeq == 0u)
                    return false;
                return maxRtSeq > maxPageUploadSeq(sp, ep);
            }
            if (m_vkPageRtOwner[sp] != rt.fbpBlock)
                return false;
            const uint64_t rtSeq = m_vkPageRtSeq[sp];
            if (rtSeq == 0u)
                return false;
            const uint64_t upSeq = maxPageUploadSeq(sp, ep);
            return rtSeq > upSeq;
        }

        bool isVramNewerThanRt(const RenderTarget &rt) const
        {
            if (rt.startPage >= 512u)
                return false;
            const uint64_t upSeq = m_vkPageUploadSeq[rt.startPage];
            const uint64_t rtSeq = (m_vkPageRtOwner[rt.startPage] == rt.fbpBlock) ? m_vkPageRtSeq[rt.startPage] : rt.lastGpuWriteSeq;
            return upSeq > rtSeq && upSeq > rt.lastCpuSyncSeq;
        }

        uint64_t maxPageUploadSeq(uint32_t sp, uint32_t ep) const
        {
            uint64_t m = 0u;
            for (uint32_t p = sp; p <= ep && p < 512u; ++p)
                m = std::max(m, m_vkPageUploadSeq[p]);
            return m;
        }

        uint64_t computePageGenHash(uint32_t startPage, uint32_t endPage) const
        {
            uint64_t h = 14695981039346656037ull;
            for (uint32_t p = startPage; p <= endPage && p < 512u; ++p)
            {
                h ^= m_vkPageGen[p];
                h *= 1099511628211ull;
            }
            return h;
        }

        void materializeLinearUploads(uint32_t sp, uint32_t ep)
        {
            for (auto &kv : m_uploadSlots)
            {
                UploadSlot &slot = kv.second;
                if (slot.swizzled || slot.linearBytes.empty())
                    continue;
                if (slot.endPage < sp || slot.startPage > ep)
                    continue;
                GSTransferCommand tr{};
                tr.bitbltbuf.dbp = slot.dbp;
                tr.bitbltbuf.dbw = static_cast<uint8_t>(slot.dbw);
                tr.bitbltbuf.dpsm = slot.dpsm;
                tr.trxpos.dsax = slot.dsax;
                tr.trxpos.dsay = slot.dsay;
                tr.trxreg.rrw = static_cast<uint16_t>(slot.rrw);
                tr.trxreg.rrh = static_cast<uint16_t>(slot.rrh);
                GSTransferSnapshot st{};
                st.x = slot.dsax;
                st.y = slot.dsay;
                st.totalPixels = slot.rrw * slot.rrh;
                st.direction = 0u;
                applyUploadChunkOnBuffer(m_vkVram.data(), tr, st, slot.linearBytes.data(), static_cast<uint32_t>(slot.linearBytes.size()));
                slot.swizzled = true;
                slot.linearBytes.clear();
                slot.linearBytes.shrink_to_fit();
            }
        }

        void uploadVramToRenderTarget(RenderTarget &rt, uint32_t copyW, uint32_t copyH, uint32_t overrideFbw = 0u)
        {
            if (m_vkVram.empty())
                return;
            copyW = std::min<uint32_t>(copyW, rt.width);
            copyH = std::min<uint32_t>(copyH, rt.height);
            if (copyW == 0u || copyH == 0u)
                return;
            const uint32_t fbw = (overrideFbw != 0u) ? overrideFbw : std::max<uint32_t>(1u, rt.fbw ? rt.fbw : rt.width / 64u);

            const void *uploadPtr = nullptr;
            auto slotIt = m_uploadSlots.find(rt.fbpBlock);
            if (slotIt != m_uploadSlots.end())
            {
                const UploadSlot &slot = slotIt->second;
                if (rt.psm == GS_PSM_CT32 && slot.dpsm == GS_PSM_CT32 &&
                    slot.dsax == 0u && slot.dsay == 0u && slot.dbw == fbw &&
                    slot.rrw >= copyW && slot.rrh >= copyH &&
                    !slot.linearBytes.empty() &&
                    slot.seq >= maxPageUploadSeq(rt.startPage, rt.endPage))
                {
                    if (slot.rrw == copyW && slot.linearBytes.size() >= static_cast<size_t>(copyW) * copyH * 4u)
                    {
                        uploadPtr = slot.linearBytes.data();
                    }
                    else if (slot.linearBytes.size() >= static_cast<size_t>(slot.rrw) * copyH * 4u)
                    {
                        m_decodeBuf.resize(static_cast<size_t>(copyW) * copyH);
                        for (uint32_t y = 0; y < copyH; ++y)
                        {
                            std::memcpy(m_decodeBuf.data() + static_cast<size_t>(y) * copyW,
                                        slot.linearBytes.data() + static_cast<size_t>(y) * slot.rrw * 4u,
                                        static_cast<size_t>(copyW) * 4u);
                        }
                        uploadPtr = m_decodeBuf.data();
                    }
                }
            }

            if (!uploadPtr)
            {
                materializeLinearUploads(rt.startPage, rt.endPage);
                m_decodeBuf.resize(static_cast<size_t>(copyW) * copyH);
                for (uint32_t y = 0; y < copyH; ++y)
                {
                    uint32_t *row = m_decodeBuf.data() + static_cast<size_t>(y) * copyW;
                    if (rt.psm == GS_PSM_CT32)
                    {
                        for (uint32_t x = 0; x < copyW; ++x)
                            row[x] = GSMem::PixelStorageTraits<GSMem::C32>::Read(m_tables.c32, m_vkVram.data(), rt.fbpBlock, fbw, x, y);
                    }
                    else if (rt.psm == GS_PSM_CT24)
                    {
                        for (uint32_t x = 0; x < copyW; ++x)
                            row[x] = (GSMem::PixelStorageTraits<GSMem::C32>::Read(m_tables.c32, m_vkVram.data(), rt.fbpBlock, fbw, x, y) & 0x00FFFFFFu) | 0x80000000u;
                    }
                    else if (rt.psm == GS_PSM_CT16S)
                    {
                        for (uint32_t x = 0; x < copyW; ++x)
                            row[x] = rgba5551To8888(GSMem::PixelStorageTraits<GSMem::C16S>::Read(m_tables.c16s, m_vkVram.data(), rt.fbpBlock, fbw, x, y));
                    }
                    else
                    {
                        for (uint32_t x = 0; x < copyW; ++x)
                            row[x] = rgba5551To8888(GSMem::PixelStorageTraits<GSMem::C16>::Read(m_tables.c16, m_vkVram.data(), rt.fbpBlock, fbw, x, y));
                    }
                }
                uploadPtr = m_decodeBuf.data();
            }

            if (m_stagingTex.img == VK_NULL_HANDLE || m_stagingTex.w != copyW || m_stagingTex.h != copyH)
            {
                retireGpuTex(m_stagingTex);
                m_stagingTex = createColorTexture(copyW, copyH);
            }
            uploadPixelsToImage(m_stagingTex, copyW, copyH, uploadPtr, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            blitTexRegion(m_stagingTex, 0, 0, static_cast<int32_t>(copyW), static_cast<int32_t>(copyH),
                          rt.tex, 0, 0, static_cast<int32_t>(std::min(scaleX(copyW), rt.tex.w)),
                          static_cast<int32_t>(std::min(scaleY(copyH), rt.tex.h)),
                          VK_FILTER_LINEAR);
            transitionTexLayout(rt.tex, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            if (m_scratchValid && m_scratchRtImg == rt.tex.img)
                m_scratchValid = false;
            if (m_scratchAlphaValid && m_scratchAlphaRtImg == rt.tex.img)
                m_scratchAlphaValid = false;
            rt.lastCpuSyncSeq = ++m_seq;
            rt.syncedW = copyW;
            rt.syncedH = copyH;
        }

        void readbackRtRegionToVkVram(RenderTarget &rt, const GSTransferCommand &tr)
        {
            const uint32_t rrw = tr.trxreg.rrw;
            const uint32_t rrh = tr.trxreg.rrh;
            if (rrw == 0u || rrh == 0u)
                return;
            const uint32_t sx0 = std::min(static_cast<uint32_t>(tr.trxpos.ssax), rt.width);
            const uint32_t sy0 = std::min(static_cast<uint32_t>(tr.trxpos.ssay), rt.height);
            const uint32_t cw = std::min(rrw, rt.width - sx0);
            const uint32_t ch = std::min(rrh, rt.height - sy0);
            if (cw == 0u || ch == 0u)
                return;

            if (m_readbackTex.img == VK_NULL_HANDLE || m_readbackTex.w != cw || m_readbackTex.h != ch)
            {
                retireGpuTex(m_readbackTex);
                m_readbackTex = createColorTexture(cw, ch);
            }

            const int32_t bsx0 = static_cast<int32_t>(std::min(scaleX0(sx0), rt.tex.w));
            const int32_t bsy0 = static_cast<int32_t>(std::min(scaleY0(sy0), rt.tex.h));
            const int32_t bsx1 = static_cast<int32_t>(std::min(scaleX(sx0 + cw), rt.tex.w));
            const int32_t bsy1 = static_cast<int32_t>(std::min(scaleY(sy0 + ch), rt.tex.h));
            blitTexRegion(rt.tex, bsx0, bsy0, std::max(bsx0 + 1, bsx1), std::max(bsy0 + 1, bsy1),
                          m_readbackTex, 0, 0, static_cast<int32_t>(cw), static_cast<int32_t>(ch),
                          VK_FILTER_LINEAR);
            transitionTexLayout(m_readbackTex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

            const VkDeviceSize byteSize = static_cast<VkDeviceSize>(cw) * ch * 4u;
            if (byteSize > m_readbackBuf.size)
                return;

            VkBufferImageCopy bic{};
            bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bic.imageExtent = {cw, ch, 1};
            vkCmdCopyImageToBuffer(m_activeCmd, m_readbackTex.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   m_readbackBuf.buf, 1, &bic);

            const bool wasOneShot = m_oneShotMode;
            flushMidFrameCmdAndRebegin();
            (void)wasOneShot;

            m_decodeBuf.resize(static_cast<size_t>(cw) * ch);
            std::memcpy(m_decodeBuf.data(), m_readbackBuf.mapped, static_cast<size_t>(byteSize));

            const uint32_t dbw = std::max<uint32_t>(tr.bitbltbuf.dbw, 1u);
            const uint8_t spsm = tr.bitbltbuf.spsm;
            const uint8_t dpsm = tr.bitbltbuf.dpsm;
            for (uint32_t y = 0; y < ch; ++y)
            {
                const uint32_t *row = m_decodeBuf.data() + static_cast<size_t>(y) * cw;
                for (uint32_t x = 0; x < cw; ++x)
                {
                    uint32_t val = row[x];
                    if (spsm == GS_PSM_T8H)
                        val = (val >> 24u) & 0xFFu;
                    else if (spsm == GS_PSM_T4HH)
                        val = (val >> 28u) & 0x0Fu;
                    else if (spsm == GS_PSM_T4HL)
                        val = (val >> 24u) & 0x0Fu;
                    else if (dpsm == GS_PSM_CT16 || dpsm == GS_PSM_CT16S)
                        val = rgba8888To5551(val);
                    writeVramSwizzled(m_tables, m_vkVram.data(), dpsm, tr.bitbltbuf.dbp, dbw,
                                      x + tr.trxpos.dsax, y + tr.trxpos.dsay, val);
                }
            }
        }

        bool blitRtRegionToGpuL2l(RenderTarget &rt, const GSTransferCommand &tr, uint64_t seq)
        {
            const uint32_t rrw = tr.trxreg.rrw;
            const uint32_t rrh = tr.trxreg.rrh;
            if (rrw == 0u || rrh == 0u)
                return false;
            const uint32_t sx0 = std::min(static_cast<uint32_t>(tr.trxpos.ssax), rt.width);
            const uint32_t sy0 = std::min(static_cast<uint32_t>(tr.trxpos.ssay), rt.height);
            const uint32_t cw = std::min(rrw, rt.width - sx0);
            const uint32_t ch = std::min(rrh, rt.height - sy0);
            if (cw == 0u || ch == 0u)
                return false;

            const uint32_t tw = scaleX(cw);
            const uint32_t th = scaleY(ch);
            GpuL2lEntry &e = m_gpuL2l[tr.bitbltbuf.dbp];
            if (e.srcTex.img == VK_NULL_HANDLE || e.texW != tw || e.texH != th)
            {
                retireGpuTex(e.srcTex);
                retireGpuTex(e.resolvedTex);
                e.srcTex = createColorTexture(tw, th);
                e.resolvedTex = createColorTexture(tw, th);
                e.texW = tw;
                e.texH = th;
            }
            e.w = cw;
            e.h = ch;
            e.spsm = tr.bitbltbuf.spsm;
            e.dpsm = tr.bitbltbuf.dpsm;
            computePageBounds(tr.bitbltbuf.dbp, std::max<uint32_t>(tr.bitbltbuf.dbw, 1u), tr.bitbltbuf.dpsm,
                              tr.trxpos.dsay + ch, e.dbpStartPage, e.dbpEndPage);
            e.seq = seq;

            const int32_t lsx0 = static_cast<int32_t>(std::min(scaleX0(sx0), rt.tex.w));
            const int32_t lsy0 = static_cast<int32_t>(std::min(scaleY0(sy0), rt.tex.h));
            const int32_t lsx1 = static_cast<int32_t>(std::min(scaleX(sx0 + cw), rt.tex.w));
            const int32_t lsy1 = static_cast<int32_t>(std::min(scaleY(sy0 + ch), rt.tex.h));
            blitTexRegion(rt.tex, lsx0, lsy0, std::max(lsx0 + 1, lsx1), std::max(lsy0 + 1, lsy1),
                          e.srcTex, 0, 0, static_cast<int32_t>(tw), static_cast<int32_t>(th),
                          VK_FILTER_NEAREST);
            transitionTexLayout(e.srcTex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            return true;
        }

        VkTex *resolveGpuL2lTexture(GpuL2lEntry &e, const uint32_t *palette, uint32_t palCount, uint64_t palHash)
        {
            if (e.resolvedTex.img != VK_NULL_HANDLE && e.resolvedSeq == e.seq && e.resolvedPalHash == palHash)
                return &e.resolvedTex;

            int mode = 3;
            if (palette && palCount > 0u)
            {
                std::array<uint32_t, 256> clutBuf{};
                const uint32_t n = std::min<uint32_t>(palCount, 256u);
                std::memcpy(clutBuf.data(), palette, n * sizeof(uint32_t));
                uploadPixelsToImage(m_clutTex, 256u, 1u, clutBuf.data(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                if (e.spsm == GS_PSM_T8H) mode = 0;
                else if (e.spsm == GS_PSM_T4HH) mode = 1;
                else if (e.spsm == GS_PSM_T4HL) mode = 2;
            }

            endActiveRenderPass();
            transitionTexLayout(e.srcTex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            transitionTexLayout(m_clutTex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            ensureRenderPassColorOnly(e.resolvedTex);

            VkViewport vp{0.0f, 0.0f, static_cast<float>(e.texW), static_cast<float>(e.texH), 0.0f, 1.0f};
            VkRect2D sc{{0, 0}, {e.texW, e.texH}};
            vkCmdSetViewport(m_activeCmd, 0, 1, &vp);
            vkCmdSetScissor(m_activeCmd, 0, 1, &sc);

            MainPushConstants pc{};
            pc.flags0 = static_cast<uint32_t>(mode);
            VkDescriptorSet ds = allocDescSet(e.srcTex.view, m_samplers[0][0][0],
                                              m_clutTex.view, m_samplers[0][0][0]);

            const GpuVertex quad[6] = {
                {-1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1, 1, 1, 1, 1},
                { 1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1, 1, 1, 1, 1},
                { 1.0f,  1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1, 1, 1, 1, 1},
                {-1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1, 1, 1, 1, 1},
                { 1.0f,  1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1, 1, 1, 1, 1},
                {-1.0f,  1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1, 1, 1, 1},
            };
            const VkDeviceSize vbOff = pushVertices(quad, 6u);
            vkCmdBindPipeline(m_activeCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeClutL2l);
            vkCmdBindDescriptorSets(m_activeCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeLayoutMain, 0, 1, &ds, 0, nullptr);
            vkCmdPushConstants(m_activeCmd, m_pipeLayoutMain, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof(MainPushConstants), &pc);
            vkCmdBindVertexBuffers(m_activeCmd, 0, 1, &m_vboRings[m_activeFi].buf, &vbOff);
            vkCmdDraw(m_activeCmd, 6, 1, 0, 0);

            endActiveRenderPass();
            e.resolvedSeq = e.seq;
            e.resolvedPalHash = palHash;
            return &e.resolvedTex;
        }

        VkTex *resolveTexture(const BatchKey &bk, const uint32_t *palette, uint32_t palCount, const GSTexaReg &texa,
                              int32_t selfRx0, int32_t selfRy0, int32_t selfRx1, int32_t selfRy1,
                              float &outUvScaleX, float &outUvScaleY, bool &outIsRt)
        {
            outUvScaleX = 1.0f;
            outUvScaleY = 1.0f;
            outIsRt = false;

            uint32_t sp = 0u, ep = 0u;
            computePageBounds(bk.tbp0, std::max<uint32_t>(bk.tbw, 1u), bk.tpsm, bk.texH, sp, ep);

            const bool fmtCompat = (bk.tpsm == GS_PSM_CT32 || bk.tpsm == GS_PSM_CT24 ||
                                    bk.tpsm == GS_PSM_CT16 || bk.tpsm == GS_PSM_CT16S);
            const bool isAlphaPalFmt = (bk.tpsm == GS_PSM_T8H || bk.tpsm == GS_PSM_T4HH || bk.tpsm == GS_PSM_T4HL);

            auto rtIt = m_renderTargets.find(bk.tbp0);
            const bool exactRtLive = (rtIt != m_renderTargets.end() && isRtLiveOnPages(rtIt->second, sp, ep, true));
            const uint64_t rtSeq = exactRtLive ? rtIt->second.lastGpuWriteSeq : 0u;

            // Check GPU-only L2L cache FIRST if newer than any co-located RT
            auto l2lIt = m_gpuL2l.find(bk.tbp0);
            if (l2lIt != m_gpuL2l.end())
            {
                GpuL2lEntry &e = l2lIt->second;
                const bool isColorL2l = (e.dpsm == GS_PSM_CT32 || e.dpsm == GS_PSM_CT24 ||
                                         e.dpsm == GS_PSM_CT16 || e.dpsm == GS_PSM_CT16S) && fmtCompat;
                if (e.srcTex.img != VK_NULL_HANDLE && e.seq >= maxPageUploadSeq(sp, ep) && e.seq >= rtSeq)
                {
                    if (isColorL2l && e.w > 0u && e.h > 0u)
                    {
                        outUvScaleX = static_cast<float>(bk.texW) / static_cast<float>(e.w);
                        outUvScaleY = static_cast<float>(bk.texH) / static_cast<float>(e.h);
                        outIsRt = true;
                        return &e.srcTex;
                    }
                    if (e.w == bk.texW && e.h == bk.texH && e.dpsm == bk.tpsm)
                    {
                        outIsRt = true;
                        return resolveGpuL2lTexture(e, palette, palCount, bk.palHash);
                    }
                }
            }

            if (exactRtLive)
            {
                RenderTarget &srcRt = rtIt->second;
                if (fmtCompat)
                {
                    outUvScaleX = static_cast<float>(bk.texW) / static_cast<float>(srcRt.width);
                    outUvScaleY = static_cast<float>(bk.texH) / static_cast<float>(srcRt.height);
                    outIsRt = true;
                    if (bk.selfOverlap)
                    {
                        ensureScratchSnapshot(srcRt, selfRx0, selfRy0, selfRx1, selfRy1);
                        return &m_scratchTex;
                    }
                    return &srcRt.tex;
                }
                if (isAlphaPalFmt)
                {
                    // Resolve T8H / T4HH / T4HL directly from live CT32 RT alpha channel via CLUT shader
                    const uint32_t cw = std::min<uint32_t>(bk.texW, srcRt.width);
                    const uint32_t ch = std::min<uint32_t>(bk.texH, srcRt.height);
                    if (cw > 0u && ch > 0u)
                    {
                        const uint32_t tw = std::min(scaleX(cw), srcRt.tex.w);
                        const uint32_t th = std::min(scaleY(ch), srcRt.tex.h);
                        GpuL2lEntry &e = m_gpuL2l[bk.tbp0];
                        if (e.srcTex.img == VK_NULL_HANDLE || e.texW != tw || e.texH != th)
                        {
                            retireGpuTex(e.srcTex);
                            retireGpuTex(e.resolvedTex);
                            e.srcTex = createColorTexture(tw, th);
                            e.resolvedTex = createColorTexture(tw, th);
                            e.texW = tw;
                            e.texH = th;
                        }
                        if (e.seq < srcRt.lastGpuWriteSeq || e.spsm != bk.tpsm)
                        {
                            e.w = cw;
                            e.h = ch;
                            e.spsm = bk.tpsm;
                            e.dpsm = bk.tpsm;
                            e.dbpStartPage = sp;
                            e.dbpEndPage = ep;
                            e.seq = srcRt.lastGpuWriteSeq;
                            blitTexRegion(srcRt.tex, 0, 0, static_cast<int32_t>(tw), static_cast<int32_t>(th),
                                          e.srcTex, 0, 0, static_cast<int32_t>(tw), static_cast<int32_t>(th),
                                          VK_FILTER_NEAREST);
                            transitionTexLayout(e.srcTex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                        }
                        outUvScaleX = static_cast<float>(bk.texW) / static_cast<float>(cw);
                        outUvScaleY = static_cast<float>(bk.texH) / static_cast<float>(ch);
                        outIsRt = true;
                        return resolveGpuL2lTexture(e, palette, palCount, bk.palHash);
                    }
                }
            }

            // Sub-RT check: ONLY if the exact texture start page is owned & freshly written by a live GPU RenderTarget
            if (sp < 512u && m_vkPageRtOwner[sp] != UINT32_MAX && m_vkPageRtOwner[sp] != bk.tbp0)
            {
                auto ownerIt = m_renderTargets.find(m_vkPageRtOwner[sp]);
                if (ownerIt != m_renderTargets.end() && isRtLiveOnPages(ownerIt->second, sp, ep))
                {
                    RenderTarget &srcRt = ownerIt->second;
                    if (fmtCompat && bk.tbp0 > srcRt.fbpBlock && ((bk.tbp0 - srcRt.fbpBlock) & 31u) == 0u)
                    {
                        const uint32_t deltaPages = (bk.tbp0 - srcRt.fbpBlock) / 32u;
                        const uint32_t pagesPerRow = std::max<uint32_t>(1u, srcRt.fbw);
                        const uint32_t pageH = (srcRt.psm == GS_PSM_CT16 || srcRt.psm == GS_PSM_CT16S) ? 64u : 32u;
                        const uint32_t offX = (deltaPages % pagesPerRow) * 64u;
                        const uint32_t offY = (deltaPages / pagesPerRow) * pageH;
                        if (offX < srcRt.width && offY < srcRt.maxWrittenY && offY < srcRt.height)
                        {
                            const uint32_t cw = std::min<uint32_t>(bk.texW, srcRt.width - offX);
                            const uint32_t ch = std::min<uint32_t>(bk.texH, srcRt.height - offY);
                            if (cw > 0u && ch > 0u)
                            {
                                const uint32_t sw = scaleX(cw);
                                const uint32_t sh = scaleY(ch);
                                ensureSubRtTexture(sw, sh);
                                const int32_t ox0 = static_cast<int32_t>(std::min(scaleX0(offX), srcRt.tex.w));
                                const int32_t oy0 = static_cast<int32_t>(std::min(scaleY0(offY), srcRt.tex.h));
                                const int32_t ox1 = static_cast<int32_t>(std::min(scaleX(offX + cw), srcRt.tex.w));
                                const int32_t oy1 = static_cast<int32_t>(std::min(scaleY(offY + ch), srcRt.tex.h));
                                blitTexRegion(srcRt.tex,
                                              ox0, oy0,
                                              std::max(ox0 + 1, ox1), std::max(oy0 + 1, oy1),
                                              m_subRtTex, 0, 0, static_cast<int32_t>(sw), static_cast<int32_t>(sh),
                                              VK_FILTER_NEAREST);
                                outUvScaleX = static_cast<float>(bk.texW) / static_cast<float>(cw);
                                outUvScaleY = static_cast<float>(bk.texH) / static_cast<float>(ch);
                                outIsRt = true;
                                return &m_subRtTex;
                            }
                        }
                    }
                    else if (srcRt.lastCpuReadbackSeq < m_vkPageRtSeq[sp] && srcRt.maxWrittenY > 0u)
                    {
                        GSTransferCommand tr{};
                        tr.bitbltbuf.sbp = srcRt.fbpBlock;
                        tr.bitbltbuf.sbw = static_cast<uint8_t>(std::max<uint32_t>(srcRt.fbw, 1u));
                        tr.bitbltbuf.spsm = srcRt.psm;
                        tr.bitbltbuf.dbp = srcRt.fbpBlock;
                        tr.bitbltbuf.dbw = static_cast<uint8_t>(std::max<uint32_t>(srcRt.fbw, 1u));
                        tr.bitbltbuf.dpsm = srcRt.psm;
                        tr.trxreg.rrw = static_cast<uint16_t>(srcRt.width);
                        tr.trxreg.rrh = static_cast<uint16_t>(std::min<uint32_t>(srcRt.maxWrittenY, srcRt.height));
                        readbackRtRegionToVkVram(srcRt, tr);
                        srcRt.lastCpuReadbackSeq = m_vkPageRtSeq[sp];
                        for (uint32_t p = sp; p <= ep && p < 512u; ++p)
                            ++m_vkPageGen[p];
                    }
                }
            }

            TexCacheKey key{bk.tbp0, bk.texW, bk.texH, bk.tbw, bk.tpsm, bk.texaPacked, bk.palHash};
            const uint64_t genHash = computePageGenHash(sp, ep);

            auto it = m_texCache.find(key);
            if (it != m_texCache.end() && it->second.pageGenHash == genHash)
            {
                it->second.lastUsedSeq = ++m_seq;
                return &it->second.tex;
            }

            bool useHashCache = false;
            TexHashKey hashKey{};
            const UploadSlot *matchingSlot = nullptr;
            {
                auto slotIt = m_uploadSlots.find(bk.tbp0);
                if (slotIt != m_uploadSlots.end())
                {
                    const UploadSlot &slot = slotIt->second;
                    if (slot.dsax == 0u && slot.dsay == 0u &&
                        slot.startPage <= sp && slot.endPage >= ep)
                    {
                        bool rtTouched = false;
                        for (uint32_t p = sp; p <= ep && p < 512u; ++p)
                        {
                            if (m_vkPageRtSeq[p] > slot.seq)
                            {
                                rtTouched = true;
                                break;
                            }
                        }
                        if (!rtTouched)
                        {
                            matchingSlot = &slot;
                            hashKey = TexHashKey{
                                slot.contentHash, bk.texW, bk.texH,
                                static_cast<uint16_t>(slot.rrw), static_cast<uint16_t>(slot.rrh),
                                bk.tbw, bk.tpsm, static_cast<uint8_t>(slot.dbw), slot.dpsm,
                                bk.texaPacked, bk.palHash};
                            useHashCache = true;
                            auto hit = m_texByHash.find(hashKey);
                            if (hit != m_texByHash.end())
                            {
                                hit->second.lastUsedSeq = ++m_seq;
                                return &hit->second.tex;
                            }
                        }
                    }
                }
            }

            const uint32_t tw = bk.texW;
            const uint32_t th = bk.texH;
            const uint32_t tbw = std::max<uint32_t>(bk.tbw, 1u);
            const void *directUploadPtr = nullptr;

            // Fast path: decode directly from deferred linear upload bytes (avoids swizzle + unswizzle round-trip!)
            if (matchingSlot && !matchingSlot->swizzled && !matchingSlot->linearBytes.empty() &&
                matchingSlot->dpsm == bk.tpsm && matchingSlot->dbw == tbw &&
                matchingSlot->rrw == tw && matchingSlot->rrh >= th)
            {
                const uint8_t *lin = matchingSlot->linearBytes.data();
                const size_t linSz = matchingSlot->linearBytes.size();
                const size_t nPx = static_cast<size_t>(tw) * th;
                if (bk.tpsm == GS_PSM_CT32 && linSz >= nPx * 4u)
                {
                    directUploadPtr = lin;
                }
                else if (bk.tpsm == GS_PSM_T8 && palette && palCount >= 256u && linSz >= nPx)
                {
                    m_decodeBuf.resize(nPx);
                    uint32_t *dst = m_decodeBuf.data();
                    for (size_t i = 0; i < nPx; ++i)
                        dst[i] = palette[lin[i]];
                    directUploadPtr = dst;
                }
                else if (bk.tpsm == GS_PSM_T4 && palette && palCount >= 16u && linSz >= (nPx + 1u) / 2u)
                {
                    m_decodeBuf.resize(nPx);
                    uint32_t *dst = m_decodeBuf.data();
                    const size_t pairs = nPx >> 1u;
                    for (size_t i = 0; i < pairs; ++i)
                    {
                        const uint8_t b = lin[i];
                        dst[i * 2u] = palette[b & 0x0Fu];
                        dst[i * 2u + 1u] = palette[(b >> 4u) & 0x0Fu];
                    }
                    if (nPx & 1u)
                        dst[nPx - 1u] = palette[lin[pairs] & 0x0Fu];
                    directUploadPtr = dst;
                }
                else if ((bk.tpsm == GS_PSM_CT16 || bk.tpsm == GS_PSM_CT16S) && linSz >= nPx * 2u)
                {
                    m_decodeBuf.resize(nPx);
                    uint32_t *dst = m_decodeBuf.data();
                    const uint16_t *src16 = reinterpret_cast<const uint16_t *>(lin);
                    for (size_t i = 0; i < nPx; ++i)
                        dst[i] = applyTexaVk(texa, bk.tpsm, rgba5551To8888(src16[i]));
                    directUploadPtr = dst;
                }
            }

            if (!directUploadPtr)
            {
                materializeLinearUploads(sp, ep);
                m_decodeBuf.resize(static_cast<size_t>(tw) * th);
                const uint8_t *vram = m_vkVram.data();

                if (bk.tpsm == GS_PSM_T4 && palette && palCount >= 16u)
                {
                    for (uint32_t y = 0; y < th; ++y)
                    {
                        uint32_t *row = m_decodeBuf.data() + static_cast<size_t>(y) * tw;
                        for (uint32_t x = 0; x < tw; ++x)
                            row[x] = palette[GSMem::PixelStorageTraits<GSMem::P4>::Read(m_tables.p4, vram, bk.tbp0, tbw, x, y) & 0x0Fu];
                    }
                }
                else if (bk.tpsm == GS_PSM_T8 && palette && palCount >= 256u)
                {
                    for (uint32_t y = 0; y < th; ++y)
                    {
                        uint32_t *row = m_decodeBuf.data() + static_cast<size_t>(y) * tw;
                        for (uint32_t x = 0; x < tw; ++x)
                            row[x] = palette[GSMem::PixelStorageTraits<GSMem::P8>::Read(m_tables.p8, vram, bk.tbp0, tbw, x, y) & 0xFFu];
                    }
                }
                else if (bk.tpsm == GS_PSM_CT32)
                {
                    for (uint32_t y = 0; y < th; ++y)
                    {
                        uint32_t *row = m_decodeBuf.data() + static_cast<size_t>(y) * tw;
                        for (uint32_t x = 0; x < tw; ++x)
                            row[x] = GSMem::PixelStorageTraits<GSMem::C32>::Read(m_tables.c32, vram, bk.tbp0, tbw, x, y);
                    }
                }
                else if (bk.tpsm == GS_PSM_CT16S)
                {
                    for (uint32_t y = 0; y < th; ++y)
                    {
                        uint32_t *row = m_decodeBuf.data() + static_cast<size_t>(y) * tw;
                        for (uint32_t x = 0; x < tw; ++x)
                            row[x] = applyTexaVk(texa, GS_PSM_CT16S, rgba5551To8888(GSMem::PixelStorageTraits<GSMem::C16S>::Read(m_tables.c16s, vram, bk.tbp0, tbw, x, y)));
                    }
                }
                else if (bk.tpsm == GS_PSM_CT16)
                {
                    for (uint32_t y = 0; y < th; ++y)
                    {
                        uint32_t *row = m_decodeBuf.data() + static_cast<size_t>(y) * tw;
                        for (uint32_t x = 0; x < tw; ++x)
                            row[x] = applyTexaVk(texa, GS_PSM_CT16, rgba5551To8888(GSMem::PixelStorageTraits<GSMem::C16>::Read(m_tables.c16, vram, bk.tbp0, tbw, x, y)));
                    }
                }
                else
                {
                    for (uint32_t y = 0; y < th; ++y)
                    {
                        uint32_t *row = m_decodeBuf.data() + static_cast<size_t>(y) * tw;
                        for (uint32_t x = 0; x < tw; ++x)
                        {
                            const uint32_t raw = readVramSwizzled(m_tables, vram, bk.tpsm, bk.tbp0, tbw, x, y);
                            if (isEightBitPsm(bk.tpsm) && palette && palCount >= 256u)
                                row[x] = palette[raw & 0xFFu];
                            else if (isFourBitPsm(bk.tpsm) && palette && palCount >= 16u)
                                row[x] = palette[raw & 0x0Fu];
                            else
                                row[x] = applyTexaVk(texa, bk.tpsm, raw);
                        }
                    }
                }
                directUploadPtr = m_decodeBuf.data();
            }

            if (useHashCache)
            {
                if (m_texByHash.size() >= 2048u)
                {
                    auto oldest = m_texByHash.begin();
                    for (auto cur = m_texByHash.begin(); cur != m_texByHash.end(); ++cur)
                        if (cur->second.lastUsedSeq < oldest->second.lastUsedSeq)
                            oldest = cur;
                    recyclePooledTex(oldest->second.tex);
                    m_texByHash.erase(oldest);
                }
                VkTex tex = createPooledTexture(tw, th);
                tex.promptKind = shsm_prompt::classifyPromptTexture(tw, th, bk.tpsm, bk.palHash);
                static const bool s_tracePromptTex = (std::getenv("PS2X_TRACE_PROMPT_TEX") != nullptr);
                if (s_tracePromptTex && tex.promptKind != 0u)
                {
                    static std::array<bool, 9> s_logged{};
                    if (!s_logged[tex.promptKind])
                    {
                        s_logged[tex.promptKind] = true;
                        std::printf("[SHSM:PROMPT_TEX] matched kind=%u %ux%u tpsm=0x%x palHash=0x%016llx (hash)\n",
                                    unsigned(tex.promptKind), tw, th, unsigned(bk.tpsm),
                                    static_cast<unsigned long long>(bk.palHash));
                        std::fflush(stdout);
                    }
                }
                else if (s_tracePromptTex && tw == 256u && th == 64u && bk.tpsm == GS_PSM_T8)
                {
                    static int s_log256 = 0;
                    if (s_log256 < 10)
                    {
                        ++s_log256;
                        std::printf("[SHSM:PROMPT_TEX] candidate 256x64 T8 palHash=0x%016llx\n",
                                    static_cast<unsigned long long>(bk.palHash));
                        std::fflush(stdout);
                    }
                }
                uploadPixelsToImage(tex, tw, th, directUploadPtr, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                auto res = m_texByHash.emplace(hashKey, TexHashEntry{tex, ++m_seq});
                return &res.first->second.tex;
            }

            if (it == m_texCache.end() && m_texCache.size() >= 2048u)
            {
                auto oldest = m_texCache.begin();
                for (auto cur = m_texCache.begin(); cur != m_texCache.end(); ++cur)
                    if (cur->second.lastUsedSeq < oldest->second.lastUsedSeq)
                        oldest = cur;
                recyclePooledTex(oldest->second.tex);
                m_texCache.erase(oldest);
            }

            if (it != m_texCache.end())
            {
                it->second.pageGenHash = genHash;
                it->second.lastUsedSeq = ++m_seq;
                it->second.tex.promptKind = shsm_prompt::classifyPromptTexture(tw, th, bk.tpsm, bk.palHash);
                uploadPixelsToImage(it->second.tex, tw, th, directUploadPtr, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                return &it->second.tex;
            }

            VkTex tex = createPooledTexture(tw, th);
            tex.promptKind = shsm_prompt::classifyPromptTexture(tw, th, bk.tpsm, bk.palHash);
            static const bool s_tracePromptTex2 = (std::getenv("PS2X_TRACE_PROMPT_TEX") != nullptr);
            if (s_tracePromptTex2 && tex.promptKind != 0u)
            {
                static std::array<bool, 9> s_logged2{};
                if (!s_logged2[tex.promptKind])
                {
                    s_logged2[tex.promptKind] = true;
                    std::printf("[SHSM:PROMPT_TEX] matched kind=%u %ux%u tpsm=0x%x palHash=0x%016llx (cache)\n",
                                unsigned(tex.promptKind), tw, th, unsigned(bk.tpsm),
                                static_cast<unsigned long long>(bk.palHash));
                    std::fflush(stdout);
                }
            }
            uploadPixelsToImage(tex, tw, th, directUploadPtr, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            auto res = m_texCache.emplace(key, TexCacheEntry{tex, sp, ep, genHash, ++m_seq});
            return &res.first->second.tex;
        }

        VkTex *getOrUpdateKbmPromptTex(uint8_t kind)
        {
            if (kind == 0u || kind >= m_kbmPromptTex.size())
                return nullptr;

            const ps2_vk_host::KeyBindings kb = ps2_vk_host::getKeyBindings();
            const bool yesNoActive = ps2_vk_host::isShsmYesNoScreenActive();
            const bool startGameActive = ps2_vk_host::isShsmStartGameScreenActive();
            const bool mouseActionActive = ps2_vk_host::isShsmPointerCursorActive() || ps2_vk_host::isShsmCameraPhotoActive();

            uint64_t h = 14695981039346656037ull;
            auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ull; };
            mix(kind);
            mix(yesNoActive ? 1ull : 0ull);
            mix(startGameActive ? 1ull : 0ull);
            mix(mouseActionActive ? 1ull : 0ull);
            mix(static_cast<uint32_t>(kb.interact));
            mix(static_cast<uint32_t>(kb.phone));
            mix(static_cast<uint32_t>(kb.cancel));
            mix(static_cast<uint32_t>(kb.flashlight));
            mix(static_cast<uint32_t>(kb.pause));
            mix(static_cast<uint32_t>(kb.zoom));
            mix(static_cast<uint32_t>(kb.sprint));
            mix(static_cast<uint32_t>(kb.lookBehind));
            mix(static_cast<uint32_t>(kb.phoneUp));
            mix(static_cast<uint32_t>(kb.phoneDown));

            const uint32_t tw = (kind == shsm_prompt::PROMPT_FONT_EUR) ? 1024u : 128u;
            const uint32_t th = (kind == shsm_prompt::PROMPT_FONT_EUR) ? 256u : 128u;

            VkTex &slot = m_kbmPromptTex[kind];
            if (slot.img == VK_NULL_HANDLE)
            {
                slot = createImage2D(tw, th, VK_FORMAT_R8G8B8A8_UNORM,
                                     VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                     VK_IMAGE_ASPECT_COLOR_BIT);
                m_kbmPromptStateHash[kind] = 0u;
            }
            if (slot.img == VK_NULL_HANDLE)
                return nullptr;

            if (m_kbmPromptStateHash[kind] != h)
            {
                if (kind == shsm_prompt::PROMPT_FONT_EUR)
                    shsm_prompt::buildKbmFontEurAtlas(m_kbmPromptPixels, kb, yesNoActive, startGameActive, mouseActionActive);
                else
                    shsm_prompt::buildKbmStandaloneIcon(m_kbmPromptPixels, kind, kb, yesNoActive);
                uploadPixelsToImage(slot, tw, th, m_kbmPromptPixels.data(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                m_kbmPromptStateHash[kind] = h;
            }
            return &slot;
        }

        void runCt16sGtoAShuffle(RenderTarget &rt)
        {
            const uint32_t sw = rt.tex.w;
            const uint32_t sh = rt.tex.h;
            ensureScratchTexture(sw, sh);
            blitTexRegion(rt.tex, 0, 0, static_cast<int32_t>(sw), static_cast<int32_t>(sh),
                          m_scratchTex, 0, 0, static_cast<int32_t>(sw), static_cast<int32_t>(sh),
                          VK_FILTER_NEAREST);
            transitionTexLayout(m_scratchTex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

            ensureRenderPassColorOnly(rt.tex);
            VkViewport vp{0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh), 0.0f, 1.0f};
            VkRect2D sc{{0, 0}, {sw, sh}};
            vkCmdSetViewport(m_activeCmd, 0, 1, &vp);
            vkCmdSetScissor(m_activeCmd, 0, 1, &sc);

            MainPushConstants pc{};
            VkDescriptorSet ds = allocDescSet(m_scratchTex.view, m_samplers[0][0][0],
                                              m_whiteTex.view, m_samplers[0][0][0]);
            const GpuVertex quad[6] = {
                {-1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1, 1, 1, 1, 1},
                { 1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1, 1, 1, 1, 1},
                { 1.0f,  1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1, 1, 1, 1, 1},
                {-1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1, 1, 1, 1, 1},
                { 1.0f,  1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1, 1, 1, 1, 1},
                {-1.0f,  1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1, 1, 1, 1},
            };
            const VkDeviceSize vbOff = pushVertices(quad, 6u);
            vkCmdBindPipeline(m_activeCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeGtoA);
            vkCmdBindDescriptorSets(m_activeCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeLayoutMain, 0, 1, &ds, 0, nullptr);
            vkCmdPushConstants(m_activeCmd, m_pipeLayoutMain, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof(MainPushConstants), &pc);
            vkCmdBindVertexBuffers(m_activeCmd, 0, 1, &m_vboRings[m_activeFi].buf, &vbOff);
            vkCmdDraw(m_activeCmd, 6, 1, 0, 0);

            endActiveRenderPass();
            m_scratchValid = false;
            m_scratchAlphaValid = false;
            rt.lastGpuWriteSeq = ++m_seq;
            markRtPagesWritten(rt, 0u, rt.maxWrittenY > 0u ? rt.maxWrittenY : rt.height, rt.lastGpuWriteSeq);
            rt.gToADoneThisPass = true;
        }

        static uint32_t computeRtHeight(uint32_t rtW, uint32_t scY1, uint8_t psm)
        {
            if (rtW >= 512u)
                return 512u;
            const uint32_t pageH = (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S) ? 64u : 32u;
            const uint32_t needed = std::min<uint32_t>(512u, std::max<uint32_t>(pageH, scY1 + 1u));
            return std::min<uint32_t>(512u, ((needed + pageH - 1u) / pageH) * pageH);
        }

        void flushDrawBatch(const BatchKey &bk, const GpuVertex *verts, size_t vertCount,
                            const uint32_t *palette, uint32_t palCount, const GSTexaReg &texa,
                            float preMinX, float preMaxX, float preMinY, float preMaxY)
        {
            if (!verts || vertCount == 0u)
                return;

            const uint32_t rtW = std::max<uint32_t>(64u, bk.fbw * 64u);
            const uint32_t rtH = computeRtHeight(rtW, bk.scY1, bk.fpsm);
            RenderTarget &rt = getOrCreateRenderTarget(bk.fbpBlock, rtW, rtH, bk.fpsm);
            const uint32_t needSyncW = std::min<uint32_t>(rt.width, std::max<uint32_t>(1u, static_cast<uint32_t>(bk.scX1) + 1u));
            const uint32_t needSyncH = std::min<uint32_t>(rt.height, std::max<uint32_t>(1u, static_cast<uint32_t>(bk.scY1) + 1u));
            if (isVramNewerThanRt(rt))
            {
                uploadVramToRenderTarget(rt, needSyncW, needSyncH);
            }
            else if (rt.lastCpuSyncSeq > 0u && rt.lastCpuSyncSeq >= rt.lastGpuWriteSeq &&
                     (needSyncW > rt.syncedW || needSyncH > rt.syncedH))
            {
                uploadVramToRenderTarget(rt, std::max(needSyncW, rt.syncedW), std::max(needSyncH, rt.syncedH));
            }
            rt.gToADoneThisPass = false;

            const uint32_t vpW = rt.tex.w;
            const uint32_t vpH = rt.tex.h;

            // Compute clamped Vulkan scissor first; skip if empty
            const uint32_t scX0 = std::min<uint32_t>(scaleX0(static_cast<uint32_t>(bk.scX0)), vpW);
            const uint32_t scY0 = std::min<uint32_t>(scaleY0(static_cast<uint32_t>(bk.scY0)), vpH);
            const uint32_t scX1 = std::min<uint32_t>(bk.scX1 >= bk.scX0 ? scaleX(static_cast<uint32_t>(bk.scX1) + 1u) : 0u, vpW);
            const uint32_t scY1 = std::min<uint32_t>(bk.scY1 >= bk.scY0 ? scaleY(static_cast<uint32_t>(bk.scY1) + 1u) : 0u, vpH);
            if (scX1 <= scX0 || scY1 <= scY0)
                return;

            DepthTarget &dt = getOrCreateDepthTarget(bk.zbpBlock, rt.width, rt.height);

            const uint32_t ztst = static_cast<uint32_t>((bk.test >> 17) & 3u);
            const bool writeDepth = (bk.zmask == 0u);

            const uint8_t alphaLow = static_cast<uint8_t>(bk.alpha & 0xFFu);
            // Suppress un-depth-tested (ZTEST=ALWAYS, z=0) Echo static-line overlay drawn over Harry & scenery.
            if (bk.primKind == 1u && bk.tme && bk.abe && alphaLow == 0x44u &&
                ztst == 1u && bk.zmask == 1u && bk.fbmsk == 0xFF000000u)
            {
                return;
            }
            const uint8_t alphaFix = static_cast<uint8_t>((bk.alpha >> 32) & 0xFFu);
            const float fixNorm = static_cast<float>(alphaFix) / 128.0f;
            const uint8_t asel = alphaLow & 3u;
            const uint8_t bsel = (alphaLow >> 2) & 3u;
            const uint8_t csel = (alphaLow >> 4) & 3u;
            const uint8_t dsel = (alphaLow >> 6) & 3u;
            const bool dateEnabled = ((bk.test >> 14) & 1ull) != 0ull &&
                                     (bk.fpsm == GS_PSM_CT32 || bk.fpsm == GS_PSM_CT16 || bk.fpsm == GS_PSM_CT16S);
            const int datm = static_cast<int>((bk.test >> 15) & 1ull);
            const uint8_t aMask = (bk.fpsm != GS_PSM_CT24) ? static_cast<uint8_t>(bk.fbmsk >> 24u) : 0xFFu;
            const uint8_t alphaWrMask = static_cast<uint8_t>(~aMask & 0xFFu);
            const bool needPartialAlphaMask = (aMask != 0x00u && aMask != 0xFFu);
            const bool isHwDstAlphaAdd = (bk.abe && alphaLow == 0x58u && !bk.pabe && !dateEnabled && !needPartialAlphaMask && (ztst != 3u || !writeDepth));
            const bool isExactHwBlend = !bk.abe || (asel == bsel) || isHwDstAlphaAdd ||
                                        alphaLow == 0x44u || alphaLow == 0x48u || alphaLow == 0x42u ||
                                        alphaLow == 0x64u || alphaLow == 0x68u || alphaLow == 0x69u ||
                                        (asel == 0u && bsel == 2u && csel == 0u && dsel == 2u) ||
                                        (asel == 2u && bsel == 0u && csel == 2u && dsel == 1u);
            const bool needsShaderBlend = bk.abe && !isExactHwBlend;
            const bool needDstSnapshot = dateEnabled || needsShaderBlend || needPartialAlphaMask;

            // Use precomputed XY bbox from vertex builder; only scan UVs when bk.selfOverlap needs exact source rect!
            const float fRtW = static_cast<float>(rt.width);
            const float fRtH = static_cast<float>(rt.height);
            const float vMinY = preMinY, vMaxY = preMaxY;
            int32_t wrX0 = static_cast<int32_t>(scX0);
            int32_t wrY0 = static_cast<int32_t>(scY0);
            int32_t wrX1 = static_cast<int32_t>(scX1);
            int32_t wrY1 = static_cast<int32_t>(scY1);
            int32_t selfRx0 = 0, selfRy0 = 0, selfRx1 = static_cast<int32_t>(vpW), selfRy1 = static_cast<int32_t>(vpH);
            if (bk.selfOverlap || needDstSnapshot || (m_scratchValid && m_scratchRtImg == rt.tex.img))
            {
                const int32_t padX = std::max<int32_t>(1, static_cast<int32_t>(std::ceil(m_scaleX)));
                const int32_t padY = std::max<int32_t>(1, static_cast<int32_t>(std::ceil(m_scaleY)));
                wrX0 = std::max<int32_t>(static_cast<int32_t>(scX0), static_cast<int32_t>(std::floor(preMinX * m_scaleX)) - padX);
                wrY0 = std::max<int32_t>(static_cast<int32_t>(scY0), static_cast<int32_t>(std::floor(preMinY * m_scaleY)) - padY);
                wrX1 = std::min<int32_t>(static_cast<int32_t>(scX1), static_cast<int32_t>(std::ceil(preMaxX * m_scaleX)) + padX);
                wrY1 = std::min<int32_t>(static_cast<int32_t>(scY1), static_cast<int32_t>(std::ceil(preMaxY * m_scaleY)) + padY);

                if (bk.selfOverlap)
                {
                    float uMin = 1e9f, uMax = -1e9f, vTexMin = 1e9f, vTexMax = -1e9f;
                    for (size_t vi = 0; vi < vertCount; ++vi)
                    {
                        const GpuVertex &v = verts[vi];
                        const float q = (std::fabs(v.q) < 1e-6f) ? 1.0f : v.q;
                        const float tu = (v.s / q) * bk.texW;
                        const float tv = (v.t / q) * bk.texH;
                        if (tu < uMin) uMin = tu;
                        if (tu > uMax) uMax = tu;
                        if (tv < vTexMin) vTexMin = tv;
                        if (tv > vTexMax) vTexMax = tv;
                    }
                    if (uMax >= uMin && vTexMax >= vTexMin &&
                        uMin >= -2.0f && vTexMin >= -2.0f && uMax <= fRtW + 2.0f && vTexMax <= fRtH + 2.0f)
                    {
                        const int32_t padSx = std::max<int32_t>(2, static_cast<int32_t>(std::ceil(2.0 * m_scaleX)));
                        const int32_t padSy = std::max<int32_t>(2, static_cast<int32_t>(std::ceil(2.0 * m_scaleY)));
                        selfRx0 = std::clamp<int32_t>(static_cast<int32_t>(std::floor(uMin * m_scaleX)) - padSx, 0, static_cast<int32_t>(vpW));
                        selfRy0 = std::clamp<int32_t>(static_cast<int32_t>(std::floor(vTexMin * m_scaleY)) - padSy, 0, static_cast<int32_t>(vpH));
                        selfRx1 = std::clamp<int32_t>(static_cast<int32_t>(std::ceil(uMax * m_scaleX)) + padSx, 0, static_cast<int32_t>(vpW));
                        selfRy1 = std::clamp<int32_t>(static_cast<int32_t>(std::ceil(vTexMax * m_scaleY)) + padSy, 0, static_cast<int32_t>(vpH));
                    }
                }
            }

            // If BOTH selfOverlap AND needDstSnapshot are active, make sure scratch covers union of read & write rects!
            if (bk.selfOverlap && needDstSnapshot)
            {
                selfRx0 = std::min(selfRx0, wrX0);
                selfRy0 = std::min(selfRy0, wrY0);
                selfRx1 = std::max(selfRx1, wrX1);
                selfRy1 = std::max(selfRy1, wrY1);
            }

            // 1) Prepare textures and optional destination snapshot BEFORE entering render pass
            VkTex *texPtr = &m_whiteTex;
            float uvScaleX = 1.0f, uvScaleY = 1.0f;
            bool isRtTex = false;
            bool isHdPromptTex = false;
            if (bk.tme)
            {
                texPtr = resolveTexture(bk, palette, palCount, texa, selfRx0, selfRy0, selfRx1, selfRy1, uvScaleX, uvScaleY, isRtTex);
                if (texPtr && texPtr->promptKind >= 5u && texPtr->promptKind <= 8u)
                {
                    ps2_vk_host::notifyShsmGestureTextureDrawn();
                }
                if (texPtr && texPtr->promptKind != 0u && ps2_vk_host::isLastInputKeyboardMouse())
                {
                    if (VkTex *kbmTex = getOrUpdateKbmPromptTex(texPtr->promptKind))
                    {
                        texPtr = kbmTex;
                        isHdPromptTex = true;
                    }
                }
            }

            const bool scratchAlreadyHasDst = isRtTex && bk.selfOverlap;
            if (needDstSnapshot && !scratchAlreadyHasDst)
            {
                const bool partialAlphaOnly = needPartialAlphaMask && !dateEnabled && !needsShaderBlend;
                if (partialAlphaOnly)
                {
                    if (!m_scratchAlphaValid || m_scratchAlphaRtImg != rt.tex.img || (m_scratchAlphaDirtyMask & aMask) != 0u)
                    {
                        ensureScratchSnapshot(rt, 0, 0, static_cast<int32_t>(vpW), static_cast<int32_t>(vpH));
                    }
                }
                else
                {
                    ensureScratchSnapshot(rt, wrX0, wrY0, wrX1, wrY1);
                }
            }

            // Ensure sampled textures are in SHADER_READ_ONLY_OPTIMAL before beginning render pass!
            if (texPtr->img == rt.tex.img)
            {
                ensureScratchSnapshot(rt, 0, 0, static_cast<int32_t>(vpW), static_cast<int32_t>(vpH));
                texPtr = &m_scratchTex;
            }
            if (texPtr->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                transitionTexLayout(*texPtr, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

            VkTex *dstTexPtr = needDstSnapshot ? &m_scratchTex : &m_whiteTex;
            if (dstTexPtr->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                transitionTexLayout(*dstTexPtr, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

            // 2) Compute pipeline states & push constants

            VkColorComponentFlags fullColorMask = 0u;
            if ((bk.fbmsk & 0x000000FFu) != 0x000000FFu) fullColorMask |= VK_COLOR_COMPONENT_R_BIT;
            if ((bk.fbmsk & 0x0000FF00u) != 0x0000FF00u) fullColorMask |= VK_COLOR_COMPONENT_G_BIT;
            if ((bk.fbmsk & 0x00FF0000u) != 0x00FF0000u) fullColorMask |= VK_COLOR_COMPONENT_B_BIT;
            if (bk.fpsm != GS_PSM_CT24 && ((bk.fbmsk & 0xFF000000u) != 0xFF000000u)) fullColorMask |= VK_COLOR_COMPONENT_A_BIT;

            uint8_t blendPreset = 0u;
            int shaderBlendMode = 0;
            if (needsShaderBlend)
            {
                shaderBlendMode = 4;
                blendPreset = 0u;
            }
            else if (isHwDstAlphaAdd)
            {
                shaderBlendMode = 5;
                blendPreset = 13u;
            }
            else if (bk.abe)
            {
                if (asel == bsel)
                    blendPreset = (dsel == 0u) ? 1u : ((dsel == 1u) ? 2u : 3u);
                else if (alphaLow == 0x44u)
                    blendPreset = 4u;
                else if (alphaLow == 0x48u)
                {
                    shaderBlendMode = 3;
                    blendPreset = 5u;
                }
                else if (alphaLow == 0x42u)
                    blendPreset = 6u;
                else if (alphaLow == 0x64u)
                    blendPreset = 7u;
                else if (alphaLow == 0x68u)
                    blendPreset = 8u;
                else if (alphaLow == 0x69u)
                {
                    shaderBlendMode = 2;
                    blendPreset = 9u;
                }
                else if (alphaLow == 0x89u)
                {
                    shaderBlendMode = 1;
                    blendPreset = 10u;
                }
                else if (asel == 0u && bsel == 2u && csel == 0u && dsel == 2u)
                    blendPreset = 11u;
                else if (asel == 2u && bsel == 0u && csel == 2u && dsel == 1u)
                    blendPreset = 12u;
            }

            const uint32_t wrapU = static_cast<uint32_t>(bk.clamp & 3u);
            const uint32_t wrapV = static_cast<uint32_t>((bk.clamp >> 2) & 3u);
            const bool canHwRepeat = !isRtTex && (std::fabs(uvScaleX - 1.0f) < 1e-4f) && (std::fabs(uvScaleY - 1.0f) < 1e-4f);
            const int repU = (wrapU == 0u && canHwRepeat) ? 1 : 0;
            const int repV = (wrapV == 0u && canHwRepeat) ? 1 : 0;
            bool useLinear = bk.linear;
            if (isHdPromptTex)
            {
                useLinear = true;
            }
            else if (!isRtTex)
            {
                if (m_gfxConfig.texFilterMode == 1)
                {
                    useLinear = true;
                }
                else if (m_gfxConfig.texFilterMode == 2)
                {
                    const bool isShadowOrLightLut =
                        (bk.texW <= 16u || bk.texH <= 16u) ||
                        dateEnabled || needsShaderBlend ||
                        (bk.abe && (alphaLow == 0x58u || alphaLow == 0x89u || alphaLow == 0x69u ||
                                    alphaLow == 0x48u || alphaLow == 0x68u || alphaLow == 0x42u));
                    if (!isShadowOrLightLut)
                        useLinear = false;
                }
            }
            VkSampler texSampler = m_samplers[useLinear ? 1 : 0][repU][repV];
            if (!isRtTex && useLinear && m_gfxConfig.anisoLevel > 1)
            {
                const int aIdx = (m_gfxConfig.anisoLevel >= 16) ? 3 : ((m_gfxConfig.anisoLevel >= 8) ? 2 : 1);
                if (m_anisoSamplers[aIdx][repU][repV] != VK_NULL_HANDLE)
                    texSampler = m_anisoSamplers[aIdx][repU][repV];
            }

            MainPushConstants pc{};
            pc.fogR = bk.fogR / 255.0f;
            pc.fogG = bk.fogG / 255.0f;
            pc.fogB = bk.fogB / 255.0f;
            // Halved vs GL [-1, 1] because Vulkan depth NDC is [0, 1]!
            // Only apply depth bias to truly blended non-depth-writing overlays (never opaque asel==bsel or depth writers).
            pc.zBias = (bk.abe && asel != bsel && !writeDepth && ztst == 2u) ? (isRtTex ? 4.0e-5f : 1.5e-5f) : 0.0f;
            pc.clampMinU = static_cast<float>((bk.clamp >> 4) & 0x3FFu);
            pc.clampMaxU = static_cast<float>((bk.clamp >> 14) & 0x3FFu);
            pc.clampMinV = static_cast<float>((bk.clamp >> 24) & 0x3FFu);
            pc.clampMaxV = static_cast<float>((bk.clamp >> 34) & 0x3FFu);
            pc.texW = static_cast<float>(std::max<uint16_t>(bk.texW, 1u));
            pc.texH = static_cast<float>(std::max<uint16_t>(bk.texH, 1u));
            pc.uvScaleX = uvScaleX;
            pc.uvScaleY = uvScaleY;

            const bool ate = (bk.test & 1ull) != 0ull;
            const uint32_t atst = static_cast<uint32_t>((bk.test >> 1) & 7u);
            const float aref = static_cast<float>((bk.test >> 4) & 0xFFu);
            const int afail = static_cast<int>((bk.test >> 12) & 3u);

            // Configurable 0..10 film-grain / static noise filter reduction (10 = default full static, 0 = off)
            float effFixNorm = fixNorm;
            const GpuVertex *drawVerts = verts;
            static const bool s_traceStatic = (std::getenv("PS2X_TRACE_STATIC") != nullptr);
            if (s_traceStatic && !isRtTex && bk.tme && bk.abe &&
                !writeDepth && ztst == 1u && bk.texW <= 256u && bk.texH <= 256u &&
                (preMaxX - preMinX) >= 500.0f && (preMaxY - preMinY) >= 430.0f)
            {
                static int s_staticLogCount = 0;
                if (s_staticLogCount < 25)
                {
                    ++s_staticLogCount;
                    std::cout << "[STATIC_TRACE] tpsm=" << int(bk.tpsm)
                              << " tex=" << bk.texW << "x" << bk.texH
                              << " wrap=" << wrapU << "," << wrapV
                              << " alpha=0x" << std::hex << int(alphaLow) << std::dec
                              << " csel=" << int(csel)
                              << " fix=" << int(alphaFix)
                              << " v0a=" << int(verts ? verts[0].a : 0)
                              << " rect=" << (preMaxX - preMinX) << "x" << (preMaxY - preMinY)
                              << std::endl;
                }
            }
            if (m_gfxConfig.staticFilterLevel < 10 && !isRtTex && bk.tme && bk.abe &&
                !writeDepth && ztst == 1u && bk.texW <= 256u && bk.texH <= 256u &&
                (wrapU == 0u && wrapV == 0u) &&
                (bk.tpsm == GS_PSM_T8 || bk.tpsm == GS_PSM_T4 || bk.tpsm == GS_PSM_T8H) &&
                (preMaxX - preMinX) >= 500.0f && (preMaxY - preMinY) >= 430.0f &&
                (alphaLow == 0x44u || alphaLow == 0x48u || alphaLow == 0x64u || alphaLow == 0x68u || alphaLow == 0x42u))
            {
                if (m_gfxConfig.staticFilterLevel <= 0)
                    return;
                const float stScale = static_cast<float>(m_gfxConfig.staticFilterLevel) * 0.1f;
                if (csel == 2u)
                {
                    effFixNorm *= stScale;
                }
                else
                {
                    m_staticScaledVerts.assign(verts, verts + vertCount);
                    for (GpuVertex &v : m_staticScaledVerts)
                    {
                        v.a = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(v.a * stScale)), 0, 255));
                    }
                    drawVerts = m_staticScaledVerts.data();
                }
            }

            pc.aref = aref;
            pc.fixAlpha = effFixNorm;
            const uint32_t effWrapU = wrapU;
            const uint32_t effWrapV = wrapV;
            pc.flags1 = (static_cast<uint32_t>(asel) & 3u) |
                        ((static_cast<uint32_t>(bsel) & 3u) << 2u) |
                        ((static_cast<uint32_t>(csel) & 3u) << 4u) |
                        ((static_cast<uint32_t>(dsel) & 3u) << 6u) |
                        ((needPartialAlphaMask ? static_cast<uint32_t>(alphaWrMask) : 0xFFu) << 8u);

            auto makeFlags0 = [&](bool useAte, bool invertAte, int sbMode) -> uint32_t {
                return (dateEnabled ? 1u : 0u) |
                       ((datm ? 1u : 0u) << 1u) |
                       ((bk.tme ? 1u : 0u) << 2u) |
                       ((static_cast<uint32_t>(bk.tfx) & 3u) << 3u) |
                       ((bk.tcc ? 1u : 0u) << 5u) |
                       ((bk.fge ? 1u : 0u) << 6u) |
                       ((useAte ? 1u : 0u) << 7u) |
                       ((atst & 7u) << 8u) |
                       ((invertAte ? 1u : 0u) << 11u) |
                       (((bk.fba & 1ull) ? 1u : 0u) << 12u) |
                       ((effWrapU & 3u) << 13u) |
                       ((effWrapV & 3u) << 15u) |
                       ((static_cast<uint32_t>(sbMode) & 7u) << 17u) |
                       ((bk.pabe ? 1u : 0u) << 20u);
            };

            const VkDeviceSize vbOff = pushVertices(drawVerts, vertCount);
            const uint32_t firstVertex = static_cast<uint32_t>(vbOff / sizeof(GpuVertex));
            VkDescriptorSet ds = allocDescSet(texPtr->view, texSampler, dstTexPtr->view, m_samplers[0][0][0]);

            ensureRenderPassColorDepth(rt, dt);

            const float clampedFixAlpha = std::min(effFixNorm, 1.0f);
            if (!m_rpStateValid || m_rpVpW != vpW || m_rpVpH != vpH)
            {
                VkViewport vp{0.0f, 0.0f, static_cast<float>(vpW), static_cast<float>(vpH), 0.0f, 1.0f};
                vkCmdSetViewport(m_activeCmd, 0, 1, &vp);
                m_rpVpW = vpW;
                m_rpVpH = vpH;
            }
            if (!m_rpStateValid || m_rpScX0 != scX0 || m_rpScY0 != scY0 || m_rpScX1 != scX1 || m_rpScY1 != scY1)
            {
                VkRect2D sc{{static_cast<int32_t>(scX0), static_cast<int32_t>(scY0)}, {scX1 - scX0, scY1 - scY0}};
                vkCmdSetScissor(m_activeCmd, 0, 1, &sc);
                m_rpScX0 = scX0;
                m_rpScY0 = scY0;
                m_rpScX1 = scX1;
                m_rpScY1 = scY1;
            }
            if (!m_rpStateValid || m_rpBlendAlpha != clampedFixAlpha)
            {
                const float bc[4] = {0.0f, 0.0f, 0.0f, clampedFixAlpha};
                vkCmdSetBlendConstants(m_activeCmd, bc);
                m_rpBlendAlpha = clampedFixAlpha;
            }
            if (m_rpBoundDesc != ds)
            {
                vkCmdBindDescriptorSets(m_activeCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeLayoutMain, 0, 1, &ds, 0, nullptr);
                m_rpBoundDesc = ds;
            }
            const VkBuffer vboBuf = m_vboRings[m_activeFi].buf;
            if (m_rpBoundVbo != vboBuf)
            {
                const VkDeviceSize zeroOff = 0ull;
                vkCmdBindVertexBuffers(m_activeCmd, 0, 1, &vboBuf, &zeroOff);
                m_rpBoundVbo = vboBuf;
            }
            m_rpStateValid = true;

            auto emitDraw = [&](bool dWrite, VkColorComponentFlags cMask, bool useAte, bool invertAte) {
                const uint32_t vCount = static_cast<uint32_t>(vertCount);
                if (isHwDstAlphaAdd)
                {
                    const VkColorComponentFlags rgbMask = cMask & ~VK_COLOR_COMPONENT_A_BIT;
                    if (rgbMask != 0u)
                    {
                        VkPipeline pipe1 = getOrCreateMainPipeline(bk.primKind, ztst, dWrite, rgbMask, blendPreset);
                        if (pipe1 != VK_NULL_HANDLE)
                        {
                            pc.flags0 = makeFlags0(useAte, invertAte, 5);
                            if (m_rpBoundPipe != pipe1)
                            {
                                vkCmdBindPipeline(m_activeCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe1);
                                m_rpBoundPipe = pipe1;
                            }
                            vkCmdPushConstants(m_activeCmd, m_pipeLayoutMain, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                               0, sizeof(MainPushConstants), &pc);
                            vkCmdDraw(m_activeCmd, vCount, 1, firstVertex, 0);
                        }
                    }
                    if (cMask != 0u)
                    {
                        VkPipeline pipe2 = getOrCreateMainPipeline(bk.primKind, ztst, (rgbMask == 0u) ? dWrite : false, cMask, blendPreset);
                        if (pipe2 != VK_NULL_HANDLE)
                        {
                            pc.flags0 = makeFlags0(useAte, invertAte, 6);
                            if (m_rpBoundPipe != pipe2)
                            {
                                vkCmdBindPipeline(m_activeCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe2);
                                m_rpBoundPipe = pipe2;
                            }
                            vkCmdPushConstants(m_activeCmd, m_pipeLayoutMain, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                               0, sizeof(MainPushConstants), &pc);
                            vkCmdDraw(m_activeCmd, vCount, 1, firstVertex, 0);
                        }
                    }
                    return;
                }
                VkPipeline pipe = getOrCreateMainPipeline(bk.primKind, ztst, dWrite, cMask, blendPreset);
                if (pipe == VK_NULL_HANDLE)
                    return;
                pc.flags0 = makeFlags0(useAte, invertAte, shaderBlendMode);
                if (m_rpBoundPipe != pipe)
                {
                    vkCmdBindPipeline(m_activeCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
                    m_rpBoundPipe = pipe;
                }
                vkCmdPushConstants(m_activeCmd, m_pipeLayoutMain, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                   0, sizeof(MainPushConstants), &pc);
                vkCmdDraw(m_activeCmd, vCount, 1, firstVertex, 0);
            };

            if (!ate || atst == 1u)
            {
                emitDraw(writeDepth, fullColorMask, false, false);
            }
            else if (afail == 0) // KEEP
            {
                emitDraw(writeDepth, fullColorMask, true, false);
            }
            else if (afail == 1) // FB_ONLY
            {
                if (!writeDepth)
                {
                    emitDraw(false, fullColorMask, false, false);
                }
                else
                {
                    emitDraw(true, fullColorMask, true, false);
                    emitDraw(false, fullColorMask, true, true);
                }
            }
            else if (afail == 2) // ZB_ONLY
            {
                emitDraw(writeDepth, fullColorMask, true, false);
                if (writeDepth)
                    emitDraw(true, 0u, true, true);
            }
            else // RGB_ONLY
            {
                emitDraw(writeDepth, fullColorMask, true, false);
                emitDraw(false, fullColorMask & ~VK_COLOR_COMPONENT_A_BIT, true, true);
            }

            ++m_curFrameBatches;
            m_curFrameVerts += static_cast<uint32_t>(vertCount);

            const uint32_t vtxMinY = static_cast<uint32_t>(std::floor(std::clamp(vMinY, 0.0f, fRtH)));
            const uint32_t vtxMaxY = static_cast<uint32_t>(std::ceil(std::clamp(vMaxY, 0.0f, fRtH)));
            const uint32_t scMinY = std::min<uint32_t>(rt.height, static_cast<uint32_t>(bk.scY0));
            const uint32_t scMaxY = std::min<uint32_t>(rt.height, static_cast<uint32_t>(bk.scY1) + 1u);
            const uint32_t writtenMinY = std::max<uint32_t>(vtxMinY, scMinY);
            const uint32_t writtenY = std::min<uint32_t>(vtxMaxY, scMaxY);
            if (writtenY > rt.maxWrittenY)
                rt.maxWrittenY = writtenY;

            rt.lastGpuWriteSeq = ++m_seq;
            if (writtenY > writtenMinY)
                markRtPagesWritten(rt, writtenMinY, writtenY, rt.lastGpuWriteSeq);
            invalidateScratchIfOverlaps(rt.tex.img, wrX0, wrY0, wrX1, wrY1);
            if (m_scratchAlphaValid && m_scratchAlphaRtImg == rt.tex.img && (fullColorMask & VK_COLOR_COMPONENT_A_BIT) != 0u)
            {
                m_scratchAlphaDirtyMask |= alphaWrMask;
            }
        }

        void executeCommandsOnVk(const std::vector<Cmd> &cmds, const std::vector<GSVertex> &vertArena,
                                 const std::vector<uint8_t> &uploadArena, const std::vector<uint32_t> &palArena, bool skipDraws = false)
        {
            BatchKey curKey{};
            bool hasBatch = false;
            std::vector<GpuVertex> &batchVerts = m_batchVerts;
            if (batchVerts.size() < 131072u)
                batchVerts.resize(131072u);
            size_t batchCount = 0u;
            const uint32_t *batchPal = nullptr;
            uint32_t batchPalCount = 0u;
            GSTexaReg batchTexa{};
            GSDrawState lastDrawState{};
            bool hasLastDrawState = false;
            float batchMinX = 1e9f, batchMaxX = -1e9f;
            float batchMinY = 1e9f, batchMaxY = -1e9f;
            float cInvW2 = 0.0f, cInvH2 = 0.0f, cOfx = 0.0f, cOfy = 0.0f;
            float cInvTexW = 1.0f, cInvTexH = 1.0f, cZs = 1.0f;

            auto flushBatch = [&]() {
                if (hasBatch && batchCount > 0u)
                {
                    flushDrawBatch(curKey, batchVerts.data(), batchCount, batchPal, batchPalCount, batchTexa, batchMinX, batchMaxX, batchMinY, batchMaxY);
                    batchCount = 0u;
                }
                hasBatch = false;
                hasLastDrawState = false;
                batchMinX = 1e9f;
                batchMaxX = -1e9f;
                batchMinY = 1e9f;
                batchMaxY = -1e9f;
            };

            auto zScaleFor = [](uint8_t zpsm) -> float {
                if (zpsm == GS_PSM_Z32) return 1.0f / 4294967295.0f;
                if (zpsm == GS_PSM_Z24) return 1.0f / 16777215.0f;
                return 1.0f / 65535.0f;
            };

            float selfOverlapMaxX = -1e9f;
            float selfWrMinX = 1e9f, selfWrMinY = 1e9f, selfWrMaxX = -1e9f, selfWrMaxY = -1e9f;

            for (const Cmd &cmd : cmds)
            {
                if (cmd.type == CmdType::Reset)
                {
                    flushBatch();
                    endActiveRenderPass();
                    std::fill(m_vkVram.begin(), m_vkVram.end(), 0u);
                    m_uploadSlots.clear();
                    for (auto &p : m_vkPageGen) ++p;
                    m_vkPageUploadSeq.fill(0u);
                    m_vkDirectUploadSeq.fill(0u);
                    m_vkPageRtOwner.fill(UINT32_MAX);
                    m_vkPageRtSeq.fill(0u);
                    m_scratchValid = false;
                    for (auto &kv : m_renderTargets)
                    {
                        kv.second.maxWrittenY = 0u;
                        kv.second.lastGpuWriteSeq = 0u;
                        kv.second.lastCpuSyncSeq = 0u;
                    }
                    continue;
                }

                if (cmd.type == CmdType::Upload)
                {
                    flushBatch();
                    if (cmd.uploadOffset + cmd.uploadSize > uploadArena.size() || cmd.uploadSize == 0u)
                        continue;
                    const uint8_t *srcData = uploadArena.data() + cmd.uploadOffset;
                    const uint32_t dbp = cmd.transfer.bitbltbuf.dbp;
                    const uint32_t dbw = std::max<uint32_t>(cmd.transfer.bitbltbuf.dbw, 1u);
                    const uint8_t dpsm = cmd.transfer.bitbltbuf.dpsm;
                    const uint16_t dsax = cmd.transfer.trxpos.dsax;
                    const uint16_t dsay = cmd.transfer.trxpos.dsay;
                    const uint32_t rrw = cmd.transfer.trxreg.rrw;
                    const uint32_t rrh = cmd.transfer.trxreg.rrh;
                    uint32_t sp = 0u, ep = 0u;
                    const uint32_t effDbw = std::max<uint32_t>(dbw, (dsax + rrw + 63u) / 64u);
                    computeUploadPageBounds(dbp, effDbw, dpsm, dsay, rrh, sp, ep);
                    const uint32_t upBlockMask = computeSinglePageBlockMask(m_tables, dbp, dpsm, dsax, dsay, rrw, rrh, sp, ep);
                    const uint64_t contentHash = hashBytes64(srcData, cmd.uploadSize);

                    auto prevIt = (dsax == 0u && dsay == 0u) ? m_uploadSlots.find(dbp) : m_uploadSlots.end();
                    if (prevIt != m_uploadSlots.end())
                    {
                        const UploadSlot &prev = prevIt->second;
                        if (prev.dbw == dbw && prev.dpsm == dpsm && prev.dsax == dsax && prev.dsay == dsay &&
                            prev.rrw == rrw && prev.rrh == rrh && prev.contentHash == contentHash)
                        {
                            bool rtTouched = false;
                            for (uint32_t p = sp; p <= ep && p < 512u; ++p)
                            {
                                if (m_vkPageRtSeq[p] > prev.seq)
                                {
                                    rtTouched = true;
                                    break;
                                }
                            }
                            if (!rtTouched)
                                continue;
                        }
                    }

                    for (auto itSlot = m_uploadSlots.begin(); itSlot != m_uploadSlots.end(); )
                    {
                        const bool sameKeyOverwrite = (dsax == 0u && dsay == 0u && itSlot->first == dbp);
                        if (!sameKeyOverwrite &&
                            uploadRegionsOverlap(itSlot->second.startPage, itSlot->second.endPage, itSlot->second.blockMask, sp, ep, upBlockMask))
                        {
                            const bool fullyCovered = (dsax == 0u && dsay == 0u &&
                                                       itSlot->second.dsax == 0u && itSlot->second.dsay == 0u &&
                                                       dbw == itSlot->second.dbw && dpsm == itSlot->second.dpsm &&
                                                       rrw >= itSlot->second.rrw && rrh >= itSlot->second.rrh &&
                                                       sp <= itSlot->second.startPage && ep >= itSlot->second.endPage &&
                                                       (sp != ep || (upBlockMask & itSlot->second.blockMask) == itSlot->second.blockMask));
                            if (!fullyCovered && !itSlot->second.swizzled && !itSlot->second.linearBytes.empty())
                                materializeLinearUploads(itSlot->second.startPage, itSlot->second.endPage);
                            itSlot = m_uploadSlots.erase(itSlot);
                        }
                        else
                        {
                            ++itSlot;
                        }
                    }

                    for (auto itL2l = m_gpuL2l.begin(); itL2l != m_gpuL2l.end(); )
                    {
                        if (!(itL2l->second.dbpEndPage < sp || itL2l->second.dbpStartPage > ep))
                        {
                            retireGpuTex(itL2l->second.srcTex);
                            retireGpuTex(itL2l->second.resolvedTex);
                            itL2l = m_gpuL2l.erase(itL2l);
                        }
                        else
                        {
                            ++itL2l;
                        }
                    }

                    const uint64_t seq = ++m_seq;
                    const bool isPartialTinyTile = (rrw < dbw * 64u) && ((rrw * rrh) <= 1024u);
                    const bool canDeferLinear = (dsax == 0u && dsay == 0u && !isPartialTinyTile &&
                                                 (dpsm == GS_PSM_CT32 || dpsm == GS_PSM_T8 || dpsm == GS_PSM_T4 ||
                                                  dpsm == GS_PSM_CT16 || dpsm == GS_PSM_CT16S));
                    if (dsax == 0u && dsay == 0u)
                    {
                        if (prevIt != m_uploadSlots.end() && !prevIt->second.swizzled && !prevIt->second.linearBytes.empty())
                        {
                            const bool fullyCovered = (dsax == 0u && dsay == 0u &&
                                                       prevIt->second.dsax == 0u && prevIt->second.dsay == 0u &&
                                                       dbw == prevIt->second.dbw && dpsm == prevIt->second.dpsm &&
                                                       rrw >= prevIt->second.rrw && rrh >= prevIt->second.rrh &&
                                                       sp <= prevIt->second.startPage && ep >= prevIt->second.endPage &&
                                                       (sp != ep || (upBlockMask & prevIt->second.blockMask) == prevIt->second.blockMask));
                            if (!fullyCovered)
                                materializeLinearUploads(prevIt->second.startPage, prevIt->second.endPage);
                        }
                        UploadSlot &slot = m_uploadSlots[dbp];
                        slot.dbp = dbp;
                        slot.dbw = dbw;
                        slot.dpsm = dpsm;
                        slot.dsax = dsax;
                        slot.dsay = dsay;
                        slot.rrw = rrw;
                        slot.rrh = rrh;
                        slot.startPage = sp;
                        slot.endPage = ep;
                        slot.blockMask = upBlockMask;
                        slot.contentHash = contentHash;
                        slot.seq = seq;

                        if (canDeferLinear)
                        {
                            slot.swizzled = false;
                            slot.linearBytes.assign(srcData, srcData + cmd.uploadSize);
                        }
                        else
                        {
                            slot.swizzled = true;
                            slot.linearBytes.clear();
                            GSTransferSnapshot st{};
                            st.x = dsax;
                            st.y = dsay;
                            st.totalPixels = rrw * rrh;
                            st.direction = 0u;
                            applyUploadChunkOnBuffer(m_vkVram.data(), cmd.transfer, st, srcData, cmd.uploadSize);
                        }
                    }
                    else
                    {
                        GSTransferSnapshot st{};
                        st.x = dsax;
                        st.y = dsay;
                        st.totalPixels = rrw * rrh;
                        st.direction = 0u;
                        applyUploadChunkOnBuffer(m_vkVram.data(), cmd.transfer, st, srcData, cmd.uploadSize);
                    }

                    if (sp < 512u)
                        m_vkDirectUploadSeq[sp] = seq;
                    for (uint32_t p = sp; p <= ep && p < 512u; ++p)
                    {
                        ++m_vkPageGen[p];
                        m_vkPageUploadSeq[p] = seq;
                    }
                    continue;
                }

                if (cmd.type == CmdType::LocalToLocal)
                {
                    flushBatch();
                    uint32_t ssp = 0u, sep = 0u;
                    computePageBounds(cmd.transfer.bitbltbuf.sbp, std::max<uint32_t>(cmd.transfer.bitbltbuf.sbw, 1u),
                                      cmd.transfer.bitbltbuf.spsm, cmd.transfer.trxpos.ssay + cmd.transfer.trxreg.rrh, ssp, sep);
                    materializeLinearUploads(ssp, sep);
                    auto rtIt = m_renderTargets.find(cmd.transfer.bitbltbuf.sbp);
                    uint32_t sp = 0u, ep = 0u;
                    const uint32_t effDbw = std::max<uint32_t>(std::max<uint32_t>(cmd.transfer.bitbltbuf.dbw, 1u),
                                                               (cmd.transfer.trxpos.dsax + cmd.transfer.trxreg.rrw + 63u) / 64u);
                    computePageBounds(cmd.transfer.bitbltbuf.dbp, effDbw, cmd.transfer.bitbltbuf.dpsm,
                                      cmd.transfer.trxpos.dsay + cmd.transfer.trxreg.rrh, sp, ep);
                    const uint64_t seq = ++m_seq;
                    bool usedGpuL2l = false;
                    if (rtIt != m_renderTargets.end() && !isVramNewerThanRt(rtIt->second) && rtIt->second.lastGpuWriteSeq > 0u)
                    {
                        const uint8_t spsm = cmd.transfer.bitbltbuf.spsm;
                        const uint8_t dpsm = cmd.transfer.bitbltbuf.dpsm;
                        const bool isAlphaToPal = (spsm == GS_PSM_T8H || spsm == GS_PSM_T4HH || spsm == GS_PSM_T4HL) &&
                                                  (dpsm == GS_PSM_T8 || dpsm == GS_PSM_T4) &&
                                                  cmd.transfer.trxpos.dsax == 0u && cmd.transfer.trxpos.dsay == 0u;
                        const bool isColorToColor = (spsm == GS_PSM_CT32 || spsm == GS_PSM_CT24 ||
                                                     spsm == GS_PSM_CT16 || spsm == GS_PSM_CT16S) &&
                                                    (dpsm == GS_PSM_CT32 || dpsm == GS_PSM_CT24 ||
                                                     dpsm == GS_PSM_CT16 || dpsm == GS_PSM_CT16S) &&
                                                    cmd.transfer.trxpos.dsax == 0u && cmd.transfer.trxpos.dsay == 0u;
                        if ((isAlphaToPal || isColorToColor) && blitRtRegionToGpuL2l(rtIt->second, cmd.transfer, seq))
                        {
                            usedGpuL2l = true;
                            if (isColorToColor)
                            {
                                auto dstRtIt = m_renderTargets.find(cmd.transfer.bitbltbuf.dbp);
                                if (dstRtIt != m_renderTargets.end())
                                {
                                    auto srcL2l = m_gpuL2l.find(cmd.transfer.bitbltbuf.dbp);
                                    if (srcL2l != m_gpuL2l.end() && srcL2l->second.srcTex.img != VK_NULL_HANDLE)
                                    {
                                        RenderTarget &dstRt = dstRtIt->second;
                                        const uint32_t cw = std::min(srcL2l->second.srcTex.w, dstRt.tex.w);
                                        const uint32_t ch = std::min(srcL2l->second.srcTex.h, dstRt.tex.h);
                                        if (cw > 0u && ch > 0u)
                                        {
                                            blitTexRegion(srcL2l->second.srcTex, 0, 0, static_cast<int32_t>(cw), static_cast<int32_t>(ch),
                                                          dstRt.tex, 0, 0, static_cast<int32_t>(cw), static_cast<int32_t>(ch),
                                                          VK_FILTER_NEAREST);
                                            transitionTexLayout(dstRt.tex, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                                            dstRt.lastGpuWriteSeq = seq;
                                            const uint32_t copiedH = std::min(srcL2l->second.h, dstRt.height);
                                            dstRt.maxWrittenY = std::max(dstRt.maxWrittenY, copiedH);
                                            markRtPagesWritten(dstRt, 0u, copiedH, seq);
                                            invalidateScratchIfOverlaps(dstRt.tex.img, 0, 0, static_cast<int32_t>(cw), static_cast<int32_t>(ch));
                                        }
                                    }
                                }
                            }
                        }
                        else
                        {
                            readbackRtRegionToVkVram(rtIt->second, cmd.transfer);
                        }
                    }
                    else
                    {
                        applyLocalToLocalOnBuffer(m_vkVram.data(), cmd.transfer);
                    }
                    if (!usedGpuL2l)
                        materializeLinearUploads(sp, ep);
                    for (auto itSlot = m_uploadSlots.begin(); itSlot != m_uploadSlots.end(); )
                    {
                        if (!(itSlot->second.endPage < sp || itSlot->second.startPage > ep))
                            itSlot = m_uploadSlots.erase(itSlot);
                        else
                            ++itSlot;
                    }
                    for (uint32_t p = sp; p <= ep && p < 512u; ++p)
                    {
                        ++m_vkPageGen[p];
                        m_vkPageUploadSeq[p] = seq;
                    }
                    continue;
                }

                if (cmd.type == CmdType::WritePixelVram)
                {
                    flushBatch();
                    const uint32_t p = (cmd.transfer.bitbltbuf.dbp / 32u) & 511u;
                    materializeLinearUploads(p, p);
                    for (auto itSlot = m_uploadSlots.begin(); itSlot != m_uploadSlots.end(); )
                    {
                        if (!(itSlot->second.endPage < p || itSlot->second.startPage > p))
                            itSlot = m_uploadSlots.erase(itSlot);
                        else
                            ++itSlot;
                    }
                    writeVramSwizzled(m_tables, m_vkVram.data(), cmd.transfer.bitbltbuf.dpsm, cmd.transfer.bitbltbuf.dbp,
                                      std::max<uint32_t>(cmd.transfer.bitbltbuf.dbw, 1u),
                                      cmd.transfer.trxpos.dsax, cmd.transfer.trxpos.dsay, cmd.clearRgba);
                    ++m_vkPageGen[p];
                    m_vkPageUploadSeq[p] = ++m_seq;
                    continue;
                }

                if (cmd.type == CmdType::Clear)
                {
                    if (skipDraws)
                        continue;
                    flushBatch();
                    const auto &ctx = cmd.drawState.context;
                    const uint32_t fbpBlock = ctx.frame.fbp * 32u;
                    const uint32_t rtW = std::max<uint32_t>(64u, std::max<uint32_t>(ctx.frame.fbw, 1u) * 64u);
                    const uint32_t rtH = computeRtHeight(rtW, ctx.scissor.y1, ctx.frame.psm);
                    RenderTarget &rt = getOrCreateRenderTarget(fbpBlock, rtW, rtH, ctx.frame.psm);

                    const uint32_t vpW = rt.tex.w;
                    const uint32_t vpH = rt.tex.h;
                    const uint32_t cx0 = std::min<uint32_t>(scaleX0(static_cast<uint32_t>(ctx.scissor.x0)), vpW);
                    const uint32_t cy0 = std::min<uint32_t>(scaleY0(static_cast<uint32_t>(ctx.scissor.y0)), vpH);
                    const uint32_t cx1 = std::min<uint32_t>(ctx.scissor.x1 >= ctx.scissor.x0 ? scaleX(static_cast<uint32_t>(ctx.scissor.x1) + 1u) : 0u, vpW);
                    const uint32_t cy1 = std::min<uint32_t>(ctx.scissor.y1 >= ctx.scissor.y0 ? scaleY(static_cast<uint32_t>(ctx.scissor.y1) + 1u) : 0u, vpH);
                    if (cx1 > cx0 && cy1 > cy0)
                    {
                        ensureRenderPassColorOnly(rt.tex);
                        const uint32_t c = cmd.clearRgba;
                        VkClearAttachment ca{};
                        ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                        ca.colorAttachment = 0u;
                        ca.clearValue.color.float32[0] = (c & 0xFFu) / 255.0f;
                        ca.clearValue.color.float32[1] = ((c >> 8) & 0xFFu) / 255.0f;
                        ca.clearValue.color.float32[2] = ((c >> 16) & 0xFFu) / 255.0f;
                        ca.clearValue.color.float32[3] = ((c >> 24) & 0xFFu) / 255.0f;
                        VkClearRect cr{};
                        cr.rect.offset = {static_cast<int32_t>(cx0), static_cast<int32_t>(cy0)};
                        cr.rect.extent = {cx1 - cx0, cy1 - cy0};
                        cr.baseArrayLayer = 0u;
                        cr.layerCount = 1u;
                        vkCmdClearAttachments(m_activeCmd, 1, &ca, 1, &cr);
                    }
                    const uint32_t clearMinY = std::min<uint32_t>(rt.height, static_cast<uint32_t>(ctx.scissor.y0));
                    const uint32_t clearMaxY = std::min<uint32_t>(rt.height, static_cast<uint32_t>(ctx.scissor.y1) + 1u);
                    if (clearMaxY > rt.maxWrittenY)
                        rt.maxWrittenY = clearMaxY;
                    rt.lastGpuWriteSeq = ++m_seq;
                    markRtPagesWritten(rt, clearMinY, clearMaxY, rt.lastGpuWriteSeq);
                    invalidateScratchIfOverlaps(rt.tex.img, static_cast<int32_t>(cx0), static_cast<int32_t>(cy0),
                                                static_cast<int32_t>(cx1), static_cast<int32_t>(cy1));
                    continue;
                }

                if (skipDraws)
                    continue;

                // CmdType::Draw
                if (cmd.vertCount == 0u || cmd.vertOffset + cmd.vertCount > vertArena.size())
                    continue;
                const GSVertex *cmdVerts = vertArena.data() + cmd.vertOffset;
                const uint32_t cmdVertCount = cmd.vertCount;
                const GSDrawState &st = cmd.drawState;
                const GSContext &ctx = st.context;

                // Fast path: identical draw state & palette to previous command in non-selfOverlap batch!
                const bool fastSameState = (hasBatch && hasLastDrawState && !curKey.selfOverlap &&
                                            cmd.palHash == curKey.palHash && batchCount + cmdVertCount * 3u < 120000u &&
                                            std::memcmp(&st, &lastDrawState, sizeof(GSDrawState)) == 0);
                if (!fastSameState)
                {
                    const uint32_t fbpBlock = ctx.frame.fbp * 32u;
                    const uint32_t fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);

                    // Detect SHSM CT16S G->A lighting channel shuffle pass on a CT32 render target
                    if (st.prim.type == GS_PRIM_SPRITE && st.prim.tme &&
                        ctx.frame.psm == GS_PSM_CT16S && ctx.tex0.psm == GS_PSM_CT16S &&
                        ctx.tex0.tbp0 == fbpBlock && ((ctx.frame.fbmsk & 0xFFFFu) == 0x3FFFu))
                    {
                        auto rtIt = m_renderTargets.find(fbpBlock);
                        if (rtIt != m_renderTargets.end() && rtIt->second.psm == GS_PSM_CT32)
                        {
                            flushBatch();
                            if (!rtIt->second.gToADoneThisPass)
                                runCt16sGtoAShuffle(rtIt->second);
                            continue;
                        }
                    }

                    BatchKey bk{};
                    bk.fbpBlock = fbpBlock;
                    bk.fbw = fbw;
                    bk.fpsm = ctx.frame.psm;
                    bk.fbmsk = ctx.frame.fbmsk;
                    bk.zbpBlock = ctx.zbuf.zbp * 32u;
                    bk.zpsm = ctx.zbuf.psm;
                    bk.zmask = ctx.zbuf.zmask ? 1u : 0u;
                    bk.scX0 = ctx.scissor.x0;
                    bk.scY0 = ctx.scissor.y0;
                    bk.scX1 = ctx.scissor.x1;
                    bk.scY1 = ctx.scissor.y1;
                    bk.alpha = ctx.alpha;
                    bk.test = ctx.test;
                    bk.clamp = ctx.clamp;
                    bk.fba = ctx.fba;
                    bk.tme = st.prim.tme ? 1u : 0u;
                    bk.abe = st.prim.abe ? 1u : 0u;
                    bk.fge = st.prim.fge ? 1u : 0u;
                    bk.pabe = st.pabe ? 1u : 0u;
                    bk.linear = st.linearFilter ? 1u : 0u;
                    bk.fogR = st.fogR;
                    bk.fogG = st.fogG;
                    bk.fogB = st.fogB;
                    if (st.prim.type == GS_PRIM_LINE || st.prim.type == GS_PRIM_LINESTRIP)
                        bk.primKind = 1u;
                    else if (st.prim.type == GS_PRIM_POINT)
                        bk.primKind = 2u;
                    else
                        bk.primKind = 0u;

                    if (st.prim.tme)
                    {
                        bk.tbp0 = ctx.tex0.tbp0;
                        bk.tbw = ctx.tex0.tbw;
                        bk.tpsm = ctx.tex0.psm;
                        bk.tfx = ctx.tex0.tfx;
                        bk.tcc = ctx.tex0.tcc;
                        bk.texW = st.textureWidth;
                        bk.texH = st.textureHeight;
                        bk.texaPacked = static_cast<uint32_t>(st.texa.ta0) |
                                        (static_cast<uint32_t>(st.texa.ta1) << 8) |
                                        (st.texa.aem ? 0x10000u : 0u);
                        bk.palHash = cmd.palHash;
                        bk.selfOverlap = (ctx.tex0.tbp0 == fbpBlock);
                    }

                    bool selfPassRestart = false;
                    float spriteMinX = 0.0f, spriteMaxX = 0.0f, spriteMinY = 0.0f, spriteMaxY = 0.0f;
                    if (bk.selfOverlap && cmdVertCount >= 2u)
                    {
                        const float oxCheck = static_cast<float>(ctx.xyoffset.ofx) * (1.0f / 16.0f);
                        const float oyCheck = static_cast<float>(ctx.xyoffset.ofy) * (1.0f / 16.0f);
                        spriteMinX = std::min(cmdVerts[0].x, cmdVerts[1].x) - oxCheck;
                        spriteMaxX = std::max(cmdVerts[0].x, cmdVerts[1].x) - oxCheck;
                        spriteMinY = std::min(cmdVerts[0].y, cmdVerts[1].y) - oyCheck;
                        spriteMaxY = std::max(cmdVerts[0].y, cmdVerts[1].y) - oyCheck;
                        if (hasBatch)
                        {
                            if (spriteMinX < selfOverlapMaxX - 0.5f)
                                selfPassRestart = true;
                            else if (st.prim.fst && selfWrMaxX > selfWrMinX)
                            {
                                const float srcMinU = std::min(cmdVerts[0].u, cmdVerts[1].u) * (1.0f / 16.0f);
                                const float srcMaxU = std::max(cmdVerts[0].u, cmdVerts[1].u) * (1.0f / 16.0f);
                                const float srcMinV = std::min(cmdVerts[0].v, cmdVerts[1].v) * (1.0f / 16.0f);
                                const float srcMaxV = std::max(cmdVerts[0].v, cmdVerts[1].v) * (1.0f / 16.0f);
                                const bool uvHitsWritten = (srcMaxU > selfWrMinX + 0.01f) && (srcMinU < selfWrMaxX - 0.01f) &&
                                                           (srcMaxV > selfWrMinY + 0.01f) && (srcMinV < selfWrMaxY - 0.01f);
                                if (uvHitsWritten)
                                    selfPassRestart = true;
                            }
                        }
                    }

                    if (hasBatch && (!(bk == curKey) || selfPassRestart || batchCount + cmdVertCount * 3u >= 120000u))
                    {
                        flushBatch();
                        selfOverlapMaxX = -1e9f;
                        selfWrMinX = selfWrMinY = 1e9f;
                        selfWrMaxX = selfWrMaxY = -1e9f;
                    }
                    if (bk.selfOverlap)
                    {
                        selfOverlapMaxX = std::max(selfOverlapMaxX, spriteMaxX);
                        selfWrMinX = std::min(selfWrMinX, spriteMinX);
                        selfWrMinY = std::min(selfWrMinY, spriteMinY);
                        selfWrMaxX = std::max(selfWrMaxX, spriteMaxX);
                        selfWrMaxY = std::max(selfWrMaxY, spriteMaxY);
                    }

                    if (!hasBatch)
                    {
                        curKey = bk;
                        hasBatch = true;
                        batchTexa = st.texa;
                        if (cmd.palOffset != UINT32_MAX && cmd.palOffset < palArena.size())
                        {
                            batchPal = palArena.data() + cmd.palOffset;
                            batchPalCount = isEightBitPsm(ctx.tex0.psm) ? 256u : 16u;
                        }
                        else
                        {
                            batchPal = nullptr;
                            batchPalCount = 0u;
                        }
                    }

                    const uint32_t rtW = std::max<uint32_t>(64u, fbw * 64u);
                    const uint32_t rtH = computeRtHeight(rtW, ctx.scissor.y1, ctx.frame.psm);
                    const uint32_t allocH = (rtW <= 256u && rtH <= 256u) ? 256u : std::max<uint32_t>(rtH, 512u);
                    auto rtExist = m_renderTargets.find(fbpBlock);
                    const uint32_t effRtW = rtW;
                    const uint32_t effRtH = (rtExist != m_renderTargets.end() && rtExist->second.fbw == fbw) ? std::max(allocH, rtExist->second.height) : allocH;
                    cInvW2 = 2.0f / static_cast<float>(effRtW);
                    cInvH2 = 2.0f / static_cast<float>(effRtH);
                    cOfx = static_cast<float>(ctx.xyoffset.ofx) * (1.0f / 16.0f);
                    cOfy = static_cast<float>(ctx.xyoffset.ofy) * (1.0f / 16.0f);
                    cInvTexW = 1.0f / static_cast<float>(std::max<uint16_t>(st.textureWidth, 1u));
                    cInvTexH = 1.0f / static_cast<float>(std::max<uint16_t>(st.textureHeight, 1u));
                    cZs = zScaleFor(ctx.zbuf.psm);
                    lastDrawState = st;
                    hasLastDrawState = true;
                }

                const float invW2 = cInvW2;
                const float invH2 = cInvH2;
                const float ofx = cOfx;
                const float ofy = cOfy;
                const float invTexW16 = cInvTexW * (1.0f / 16.0f);
                const float invTexH16 = cInvTexH * (1.0f / 16.0f);
                const float zs = cZs;
                const bool isFst = st.prim.fst;
                constexpr float kInv255 = 1.0f / 255.0f;

                float locMinX = batchMinX, locMaxX = batchMaxX;
                float locMinY = batchMinY, locMaxY = batchMaxY;
                auto fillVert = [&](GpuVertex &gv, const GSVertex &v, const GSVertex &colSrc) {
                    const float px = v.x - ofx;
                    const float py = v.y - ofy;
                    if (px < locMinX) locMinX = px;
                    if (px > locMaxX) locMaxX = px;
                    if (py < locMinY) locMinY = py;
                    if (py > locMaxY) locMaxY = py;
                    gv.x = px * invW2 - 1.0f;
                    gv.y = py * invH2 - 1.0f;
                    float z = static_cast<float>(v.z) * zs;
                    if (z < 0.0f) z = 0.0f;
                    else if (z > 1.0f) z = 1.0f;
                    gv.z = z;
                    if (isFst)
                    {
                        gv.s = static_cast<float>(v.u) * invTexW16;
                        gv.t = static_cast<float>(v.v) * invTexH16;
                        gv.q = 1.0f;
                    }
                    else
                    {
                        gv.s = v.s;
                        gv.t = v.t;
                        gv.q = v.q;
                    }
                    gv.r = static_cast<float>(colSrc.r) * kInv255;
                    gv.g = static_cast<float>(colSrc.g) * kInv255;
                    gv.b = static_cast<float>(colSrc.b) * kInv255;
                    gv.a = static_cast<float>(colSrc.a) * kInv255;
                    gv.fog = static_cast<float>(v.fog) * kInv255;
                };

                if ((st.prim.type == GS_PRIM_TRIANGLE || st.prim.type == GS_PRIM_TRISTRIP || st.prim.type == GS_PRIM_TRIFAN) && cmdVertCount >= 3u)
                {
                    if (batchCount + cmdVertCount > batchVerts.size())
                        batchVerts.resize(batchCount + cmdVertCount + 4096u);
                    GpuVertex *dst = batchVerts.data() + batchCount;
                    if (st.prim.iip)
                    {
                        for (uint32_t i = 0; i + 2u < cmdVertCount; i += 3u)
                        {
                            fillVert(dst[0], cmdVerts[i], cmdVerts[i]);
                            fillVert(dst[1], cmdVerts[i + 1u], cmdVerts[i + 1u]);
                            fillVert(dst[2], cmdVerts[i + 2u], cmdVerts[i + 2u]);
                            dst += 3;
                        }
                    }
                    else
                    {
                        for (uint32_t i = 0; i + 2u < cmdVertCount; i += 3u)
                        {
                            const GSVertex &v2 = cmdVerts[i + 2u];
                            fillVert(dst[0], cmdVerts[i], v2);
                            fillVert(dst[1], cmdVerts[i + 1u], v2);
                            fillVert(dst[2], v2, v2);
                            dst += 3;
                        }
                    }
                    batchCount = static_cast<size_t>(dst - batchVerts.data());
                }
                else if (st.prim.type == GS_PRIM_SPRITE && cmdVertCount >= 2u)
                {
                    const size_t maxOut = static_cast<size_t>(cmdVertCount / 2u) * 6u;
                    if (batchCount + maxOut > batchVerts.size())
                        batchVerts.resize(batchCount + maxOut + 4096u);
                    GpuVertex *dst = batchVerts.data() + batchCount;
                    const bool isSelfRt = (st.prim.tme && ctx.tex0.tbp0 == ctx.frame.fbp * 32u);
                    const bool doLinearHalfTexel = (st.prim.tme && isFst && st.linearFilter);
                    for (uint32_t i = 0; i + 1u < cmdVertCount; i += 2u)
                    {
                        const GSVertex &v0 = cmdVerts[i];
                        const GSVertex &v1 = cmdVerts[i + 1u];
                        GpuVertex tl, br;
                        fillVert(tl, v0, v1);
                        fillVert(br, v1, v1);
                        if (doLinearHalfTexel)
                        {
                            const float dx = v1.x - v0.x;
                            const float dy = v1.y - v0.y;
                            if (std::fabs(dx) > 0.5f)
                            {
                                const float ds = -0.5f * (br.s - tl.s) / dx;
                                tl.s += ds;
                                br.s += ds;
                            }
                            if (std::fabs(dy) > 0.5f)
                            {
                                const float dt = -0.5f * (br.t - tl.t) / dy;
                                tl.t += dt;
                                br.t += dt;
                            }
                        }
                        else if (isSelfRt && isFst)
                        {
                            // PS2 1:1 NEAREST self-RT portal/mask sprites pass u = x + 0.5, v = y + 0.5 (int16 +8).
                            // At 3x upscaling, +0.5 PS2 texels = +1.5 host pixels, misaligning doorway Z/alpha masks!
                            const float u0 = static_cast<float>(v0.u) * (1.0f / 16.0f);
                            const float v0f = static_cast<float>(v0.v) * (1.0f / 16.0f);
                            const float u1 = static_cast<float>(v1.u) * (1.0f / 16.0f);
                            const float v1f = static_cast<float>(v1.v) * (1.0f / 16.0f);
                            const float px0 = v0.x - ofx, py0 = v0.y - ofy;
                            const float px1 = v1.x - ofx, py1 = v1.y - ofy;
                            if (std::fabs((u0 - px0) - 0.5f) < 0.08f && std::fabs((u1 - px1) - 0.5f) < 0.08f)
                            {
                                tl.s = px0 * cInvTexW;
                                br.s = px1 * cInvTexW;
                            }
                            if (std::fabs((v0f - py0) - 0.5f) < 0.08f && std::fabs((v1f - py1) - 0.5f) < 0.08f)
                            {
                                tl.t = py0 * cInvTexH;
                                br.t = py1 * cInvTexH;
                            }
                        }
                        tl.z = br.z;
                        tl.fog = br.fog;
                        GpuVertex tr = tl;
                        tr.x = br.x;
                        tr.s = br.s;
                        tr.q = br.q;
                        GpuVertex bl = br;
                        bl.x = tl.x;
                        bl.s = tl.s;
                        bl.q = tl.q;
                        dst[0] = tl;
                        dst[1] = tr;
                        dst[2] = br;
                        dst[3] = tl;
                        dst[4] = br;
                        dst[5] = bl;
                        dst += 6;
                    }
                    batchCount = static_cast<size_t>(dst - batchVerts.data());
                }
                else if ((st.prim.type == GS_PRIM_LINE || st.prim.type == GS_PRIM_LINESTRIP) && cmdVertCount >= 2u)
                {
                    if (batchCount + cmdVertCount > batchVerts.size())
                        batchVerts.resize(batchCount + cmdVertCount + 4096u);
                    GpuVertex *dst = batchVerts.data() + batchCount;
                    for (uint32_t i = 0; i + 1u < cmdVertCount; i += 2u)
                    {
                        const GSVertex &v0 = cmdVerts[i];
                        const GSVertex &v1 = cmdVerts[i + 1u];
                        fillVert(dst[0], v0, st.prim.iip ? v0 : v1);
                        fillVert(dst[1], v1, v1);
                        dst += 2;
                    }
                    batchCount = static_cast<size_t>(dst - batchVerts.data());
                }
                else if (st.prim.type == GS_PRIM_POINT && cmdVertCount >= 1u)
                {
                    if (batchCount + cmdVertCount > batchVerts.size())
                        batchVerts.resize(batchCount + cmdVertCount + 4096u);
                    GpuVertex *dst = batchVerts.data() + batchCount;
                    for (uint32_t i = 0; i < cmdVertCount; ++i)
                    {
                        fillVert(*dst++, cmdVerts[i], cmdVerts[i]);
                    }
                    batchCount = static_cast<size_t>(dst - batchVerts.data());
                }
                batchMinX = locMinX;
                batchMaxX = locMaxX;
                batchMinY = locMinY;
                batchMaxY = locMaxY;
            }

            flushBatch();
        }

        DisplayResult processPendingFramesOnVk(const GSPresentationRequest &request)
        {
            DisplayResult out{};

            std::deque<CompletedFrame> frames;
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                if (m_completedFrames.size() <= 2u)
                {
                    // Process at most 1 GS frame per host renderFrame when not falling behind,
                    // preventing 2x Render ms spikes followed by 0-draw frames.
                    if (!m_completedFrames.empty())
                    {
                        frames.push_back(std::move(m_completedFrames.front()));
                        m_completedFrames.pop_front();
                    }
                }
                else
                {
                    frames.swap(m_completedFrames);
                }
            }
            m_queueCv.notify_all();

            if (frames.empty() && m_hasCachedDisplayRt)
            {
                auto it = m_renderTargets.find(m_cachedDisplayFbpBlock);
                if (it != m_renderTargets.end())
                {
                    out.rt = &it->second;
                    out.texW = m_cachedDisplayTexW;
                    out.texH = m_cachedDisplayTexH;
                    out.dispW = m_cachedDisplayW;
                    out.dispH = m_cachedDisplayH;
                    out.hasNewFrame = false;
                    return out;
                }
            }

            const size_t totalQueued = frames.size();
            for (size_t fi = 0; fi < totalQueued; ++fi)
            {
                CompletedFrame &f = frames[fi];
                const bool skipOldDraws = (totalQueued > 2u && fi + 2u < totalQueued);
                if (!f.cmds.empty())
                {
                    m_lastVsyncTick = request.vsyncTick;
                    executeCommandsOnVk(f.cmds, f.vertArena, f.uploadArena, f.palArena, skipOldDraws);
                }
                if (f.hasFlipRegs)
                {
                    m_hasLatchedFlipRegs = true;
                    m_latchedPmode = f.pmode;
                    m_latchedDispfb1 = f.dispfb1;
                    m_latchedDisplay1 = f.display1;
                    m_latchedDispfb2 = f.dispfb2;
                    m_latchedDisplay2 = f.display2;
                }
            }

            if (!frames.empty())
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                for (CompletedFrame &f : frames)
                {
                    if (m_freeFrames.size() < 6u)
                    {
                        f.cmds.clear();
                        f.vertArena.clear();
                        f.uploadArena.clear();
                        f.palArena.clear();
                        f.hasFlipRegs = false;
                        m_freeFrames.push_back(std::move(f));
                    }
                }
            }

            const uint64_t effPmode = m_hasLatchedFlipRegs ? m_latchedPmode : request.pmode;
            const uint64_t effDispfb1 = m_hasLatchedFlipRegs ? m_latchedDispfb1 : request.dispfb1;
            const uint64_t effDisplay1 = m_hasLatchedFlipRegs ? m_latchedDisplay1 : request.display1;
            const uint64_t effDispfb2 = m_hasLatchedFlipRegs ? m_latchedDispfb2 : request.dispfb2;
            const uint64_t effDisplay2 = m_hasLatchedFlipRegs ? m_latchedDisplay2 : request.display2;

            const bool en1 = (effPmode & 0x1ull) != 0ull;
            const bool en2 = (effPmode & 0x2ull) != 0ull;
            auto decodeDf = [](uint64_t df) -> GSFrameReg {
                GSFrameReg f{};
                f.fbp = static_cast<uint32_t>(df & 0x1FFu);
                f.fbw = static_cast<uint32_t>((df >> 9) & 0x3Fu);
                f.psm = static_cast<uint8_t>((df >> 15) & 0x1Fu);
                return f;
            };
            auto decodeSize = [](uint64_t disp, uint32_t &w, uint32_t &h) {
                const uint32_t dw = static_cast<uint32_t>((disp >> 32) & 0x0FFFu);
                const uint32_t dh = static_cast<uint32_t>((disp >> 44) & 0x07FFu);
                const uint32_t magh = static_cast<uint32_t>((disp >> 23) & 0x0Fu);
                w = (dw + 1u) / (magh + 1u);
                h = dh + 1u;
                if (w < 64u || h < 64u) { w = 640u; h = 448u; }
                w = std::min<uint32_t>(w, 640u);
                h = std::min<uint32_t>(h, 512u);
            };

            GSFrameReg df1 = decodeDf(effDispfb1);
            GSFrameReg df2 = decodeDf(effDispfb2);
            uint32_t w1 = 0u, h1 = 0u, w2 = 0u, h2 = 0u;
            decodeSize(effDisplay1, w1, h1);
            decodeSize(effDisplay2, w2, h2);
            const bool valid1 = en1 && (df1.fbw != 0u || effDisplay1 != 0ull);
            const bool valid2 = en2 && (df2.fbw != 0u || effDisplay2 != 0ull);

            GSFrameReg sel = valid1 ? df1 : (valid2 ? df2 : request.contextFrames[0]);
            uint32_t dispW = valid1 ? w1 : (valid2 ? w2 : 640u);
            uint32_t dispH = valid1 ? h1 : (valid2 ? h2 : 448u);
            uint32_t fbpBlock = sel.fbp * 32u;
            if (!m_hasLatchedFlipRegs && request.hasPreferredSource && request.preferredDestFbp == sel.fbp &&
                (request.preferredSource.fbw != 0u || request.preferredSource.fbp != sel.fbp))
            {
                sel = request.preferredSource;
                fbpBlock = sel.fbp;
            }
            if (sel.fbw == 0u)
                sel.fbw = std::max<uint32_t>(1u, (dispW + 63u) / 64u);

            RenderTarget &rt = getOrCreateRenderTarget(fbpBlock, sel.fbw * 64u, std::max<uint32_t>(dispH, 448u), sel.psm);
            if (isVramNewerThanRt(rt))
            {
                uploadVramToRenderTarget(rt, dispW, dispH, sel.fbw);
            }

            out.rt = &rt;
            out.texW = rt.tex.w;
            out.texH = rt.tex.h;
            out.dispW = std::min<uint32_t>(scaleX(std::min<uint32_t>(dispW, rt.width)), rt.tex.w);
            out.dispH = std::min<uint32_t>(scaleY(std::min<uint32_t>(dispH, rt.height)), rt.tex.h);
            out.hasNewFrame = !frames.empty();

            m_cachedDisplayFbpBlock = rt.fbpBlock;
            m_cachedDisplayTexW = out.texW;
            m_cachedDisplayTexH = out.texH;
            m_cachedDisplayW = out.dispW;
            m_cachedDisplayH = out.dispH;
            m_hasCachedDisplayRt = true;
            return out;
        }

        void commitProducerFrameNoFlip()
        {
            flushPendingUploadToProd();
            if (m_prodCmds.empty())
                return;
            std::lock_guard<std::mutex> lock(m_queueMutex);
            CompletedFrame f{};
            f.cmds.swap(m_prodCmds);
            f.vertArena.swap(m_prodVertArena);
            f.uploadArena.swap(m_prodUploadArena);
            f.palArena.swap(m_prodPalArena);
            m_completedFrames.push_back(std::move(f));
            m_lastPalOffset = UINT32_MAX;
            m_queueCv.notify_all();
        }

        uint32_t lookupClutCpu(const GSDrawState &state, uint8_t index, uint8_t cpsm, uint8_t csm, uint8_t csa, uint8_t sourcePsm) const
        {
            const bool sixteenBit = (cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S);
            const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
            const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
            const uint32_t srcIdx = isFourBitPsm(sourcePsm) ? (static_cast<uint32_t>(index) & 0x0Fu) : static_cast<uint32_t>(index);
            uint32_t clutIdx = (clutBase + srcIdx) & (sixteenBit ? 0x1FFu : 0x0FFu);
            if (!sixteenBit && csm == 0u && isEightBitPsm(sourcePsm))
            {
                const uint32_t block = std::min((srcIdx & 0xF0u) + clutBase, 240u);
                clutIdx = block + (srcIdx & 0x0Fu);
            }
            switch (cpsm)
            {
            case GS_PSM_CT32:
            {
                const uint32_t raw = static_cast<uint32_t>(m_clut[clutIdx]) | (static_cast<uint32_t>(m_clut[clutIdx + 256u]) << 16u);
                return applyTexaVk(state.texa, cpsm, raw);
            }
            case GS_PSM_CT24:
            {
                const uint32_t raw = static_cast<uint32_t>(m_clut[clutIdx]) | (static_cast<uint32_t>(m_clut[clutIdx + 256u]) << 16u);
                return applyTexaVk(state.texa, cpsm, raw & 0x00FFFFFFu);
            }
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
                return applyTexaVk(state.texa, cpsm, rgba5551To8888(m_clut[clutIdx]));
            default:
                return 0xFFFF00FFu;
            }
        }

        void flushPendingUploadToProd()
        {
            if (m_pendingUploadBytes.empty())
                return;
            Cmd cmd{};
            cmd.type = CmdType::Upload;
            cmd.transfer = m_transfer;
            cmd.uploadOffset = static_cast<uint32_t>(m_prodUploadArena.size());
            cmd.uploadSize = static_cast<uint32_t>(m_pendingUploadBytes.size());
            m_prodUploadArena.insert(m_prodUploadArena.end(), m_pendingUploadBytes.begin(), m_pendingUploadBytes.end());
            m_pendingUploadBytes.clear();
            m_prodCmds.push_back(cmd);
        }

        void applyUploadChunkOnBuffer(uint8_t *vram, const GSTransferCommand &tr, GSTransferSnapshot &st, const uint8_t *data, uint32_t sizeBytes) const
        {
            if (!vram || !data || sizeBytes == 0u || st.direction != 0u)
                return;
            const uint32_t rrw = tr.trxreg.rrw;
            const uint32_t rrh = tr.trxreg.rrh;
            if (rrw == 0u || rrh == 0u)
                return;
            const uint32_t dbp = tr.bitbltbuf.dbp;
            const uint32_t dbw = std::max<uint32_t>(tr.bitbltbuf.dbw, 1u);
            const uint8_t dpsm = tr.bitbltbuf.dpsm;
            const uint32_t dsax = tr.trxpos.dsax;
            const uint32_t xEnd = dsax + rrw;

            uint32_t remaining = st.totalPixels - st.copiedPixels;
            if (remaining == 0u)
            {
                st.direction = 3u;
                return;
            }

            if (dpsm == GS_PSM_CT32 || dpsm == GS_PSM_Z32)
            {
                const uint32_t count = std::min<uint32_t>(sizeBytes / 4u, remaining);
                const uint32_t *src = reinterpret_cast<const uint32_t *>(data);
                uint32_t x = st.x, y = st.y;
                for (uint32_t i = 0; i < count; ++i)
                {
                    GSMem::PixelStorageTraits<GSMem::C32>::Write(m_tables.c32, vram, dbp, dbw, x, y, src[i]);
                    if (++x == xEnd) { x = dsax; ++y; }
                }
                st.x = x; st.y = y; st.copiedPixels += count;
            }
            else if (dpsm == GS_PSM_T8)
            {
                const uint32_t count = std::min<uint32_t>(sizeBytes, remaining);
                uint32_t x = st.x, y = st.y;
                for (uint32_t i = 0; i < count; ++i)
                {
                    GSMem::PixelStorageTraits<GSMem::P8>::Write(m_tables.p8, vram, dbp, dbw, x, y, data[i]);
                    if (++x == xEnd) { x = dsax; ++y; }
                }
                st.x = x; st.y = y; st.copiedPixels += count;
            }
            else if (dpsm == GS_PSM_T4)
            {
                const uint32_t count = std::min<uint32_t>(sizeBytes * 2u, remaining);
                uint32_t x = st.x, y = st.y;
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint8_t b = data[i >> 1u];
                    const uint8_t n = (i & 1u) ? ((b >> 4u) & 0x0Fu) : (b & 0x0Fu);
                    GSMem::PixelStorageTraits<GSMem::P4>::Write(m_tables.p4, vram, dbp, dbw, x, y, n);
                    if (++x == xEnd) { x = dsax; ++y; }
                }
                st.x = x; st.y = y; st.copiedPixels += count;
            }
            else if (dpsm == GS_PSM_CT16 || dpsm == GS_PSM_CT16S || dpsm == GS_PSM_Z16 || dpsm == GS_PSM_Z16S)
            {
                const uint32_t count = std::min<uint32_t>(sizeBytes / 2u, remaining);
                const uint16_t *src = reinterpret_cast<const uint16_t *>(data);
                uint32_t x = st.x, y = st.y;
                const bool is16S = (dpsm == GS_PSM_CT16S || dpsm == GS_PSM_Z16S);
                for (uint32_t i = 0; i < count; ++i)
                {
                    if (is16S)
                        GSMem::PixelStorageTraits<GSMem::C16S>::Write(m_tables.c16s, vram, dbp, dbw, x, y, src[i]);
                    else
                        GSMem::PixelStorageTraits<GSMem::C16>::Write(m_tables.c16, vram, dbp, dbw, x, y, src[i]);
                    if (++x == xEnd) { x = dsax; ++y; }
                }
                st.x = x; st.y = y; st.copiedPixels += count;
            }
            else if (dpsm == GS_PSM_CT24 || dpsm == GS_PSM_Z24)
            {
                const uint32_t count = std::min<uint32_t>(sizeBytes / 3u, remaining);
                uint32_t x = st.x, y = st.y;
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint32_t v = data[i * 3] | (static_cast<uint32_t>(data[i * 3 + 1]) << 8) | (static_cast<uint32_t>(data[i * 3 + 2]) << 16);
                    writeVramSwizzled(m_tables, vram, dpsm, dbp, dbw, x, y, v);
                    if (++x == xEnd) { x = dsax; ++y; }
                }
                st.x = x; st.y = y; st.copiedPixels += count;
            }
            else if (dpsm == GS_PSM_T8H)
            {
                const uint32_t count = std::min<uint32_t>(sizeBytes, remaining);
                uint32_t x = st.x, y = st.y;
                for (uint32_t i = 0; i < count; ++i)
                {
                    writeVramSwizzled(m_tables, vram, dpsm, dbp, dbw, x, y, data[i]);
                    if (++x == xEnd) { x = dsax; ++y; }
                }
                st.x = x; st.y = y; st.copiedPixels += count;
            }
            else if (dpsm == GS_PSM_T4HL || dpsm == GS_PSM_T4HH)
            {
                const uint32_t count = std::min<uint32_t>(sizeBytes * 2u, remaining);
                uint32_t x = st.x, y = st.y;
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint8_t b = data[i >> 1u];
                    const uint8_t n = (i & 1u) ? ((b >> 4u) & 0x0Fu) : (b & 0x0Fu);
                    writeVramSwizzled(m_tables, vram, dpsm, dbp, dbw, x, y, n);
                    if (++x == xEnd) { x = dsax; ++y; }
                }
                st.x = x; st.y = y; st.copiedPixels += count;
            }

            if (st.copiedPixels >= st.totalPixels)
            {
                st.direction = 3u;
                st.totalPixels = 0u;
            }
        }

        void applyLocalToLocalOnBuffer(uint8_t *vram, const GSTransferCommand &tr) const
        {
            if (!vram)
                return;
            const uint32_t rrw = tr.trxreg.rrw;
            const uint32_t rrh = tr.trxreg.rrh;
            const uint32_t sbw = std::max<uint32_t>(tr.bitbltbuf.sbw, 1u);
            const uint32_t dbw = std::max<uint32_t>(tr.bitbltbuf.dbw, 1u);
            for (uint32_t y = 0; y < rrh; ++y)
            {
                const uint32_t yy = (tr.trxpos.dir & 1u) ? (rrh - 1u - y) : y;
                for (uint32_t x = 0; x < rrw; ++x)
                {
                    const uint32_t xx = (tr.trxpos.dir & 2u) ? (rrw - 1u - x) : x;
                    const uint32_t v = readVramSwizzled(m_tables, vram, tr.bitbltbuf.spsm, tr.bitbltbuf.sbp, sbw,
                                                        xx + tr.trxpos.ssax, yy + tr.trxpos.ssay);
                    writeVramSwizzled(m_tables, vram, tr.bitbltbuf.dpsm, tr.bitbltbuf.dbp, dbw,
                                      xx + tr.trxpos.dsax, yy + tr.trxpos.dsay, v);
                }
            }
        }

        void performLocalToHostLocked()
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
            for (uint32_t p = 0; p < total; ++p)
            {
                const uint32_t x = p % rrw, y = p / rrw;
                const uint32_t v = readVramSwizzled(m_tables, m_vram, spsm, m_transfer.bitbltbuf.sbp, sbw,
                                                    x + m_transfer.trxpos.ssax, y + m_transfer.trxpos.ssay);
                if (bpp == 32)
                {
                    m_localToHostBuffer.push_back(static_cast<uint8_t>(v));
                    m_localToHostBuffer.push_back(static_cast<uint8_t>(v >> 8));
                    m_localToHostBuffer.push_back(static_cast<uint8_t>(v >> 16));
                    m_localToHostBuffer.push_back(static_cast<uint8_t>(v >> 24));
                }
                else if (bpp == 24)
                {
                    m_localToHostBuffer.push_back(static_cast<uint8_t>(v));
                    m_localToHostBuffer.push_back(static_cast<uint8_t>(v >> 8));
                    m_localToHostBuffer.push_back(static_cast<uint8_t>(v >> 16));
                }
                else if (bpp == 16)
                {
                    m_localToHostBuffer.push_back(static_cast<uint8_t>(v));
                    m_localToHostBuffer.push_back(static_cast<uint8_t>(v >> 8));
                }
                else if (bpp == 8)
                {
                    m_localToHostBuffer.push_back(static_cast<uint8_t>(v));
                }
            }
            m_transferState.copiedPixels = total;
            m_transferState.localToHostPendingBytes = m_localToHostBuffer.size();
        }

        // =========================================================================
        // Members
        // =========================================================================

        VramSwizzleTables m_tables{};
        bool m_vkReady = false;
        int m_scale = 3;
        double m_scaleX = 3.0;
        double m_scaleY = 3.0;
        GLFWwindow *m_window = nullptr;

        VkInstance m_instance = VK_NULL_HANDLE;
        VkSurfaceKHR m_surface = VK_NULL_HANDLE;
        VkPhysicalDevice m_physDevice = VK_NULL_HANDLE;
        VkDevice m_device = VK_NULL_HANDLE;
        uint32_t m_graphicsFamily = UINT32_MAX;
        uint32_t m_presentFamily = UINT32_MAX;
        VkQueue m_graphicsQueue = VK_NULL_HANDLE;
        VkQueue m_presentQueue = VK_NULL_HANDLE;
        VkQueue m_auxQueue = VK_NULL_HANDLE;
        VkQueue m_acquireQueue = VK_NULL_HANDLE;
        std::string m_gpuName;

        VkFormat m_swapFormat = VK_FORMAT_B8G8R8A8_UNORM;
        VkColorSpaceKHR m_swapColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        VkExtent2D m_swapExtent{};
        uint32_t m_swapMinImageCount = 2u;
        VkSwapchainKHR m_swapchain = VK_NULL_HANDLE;
        std::vector<VkImage> m_swapImages;
        std::vector<VkImageView> m_swapViews;
        std::vector<VkFramebuffer> m_swapFramebuffers;
        std::vector<VkSemaphore> m_renderFinishedSems;

        VkRenderPass m_rpColorDepth = VK_NULL_HANDLE;
        VkRenderPass m_rpColorOnly = VK_NULL_HANDLE;
        VkRenderPass m_rpSwapchain = VK_NULL_HANDLE;
        VkDescriptorSetLayout m_dsLayout2Tex = VK_NULL_HANDLE;
        VkPipelineLayout m_pipeLayoutMain = VK_NULL_HANDLE;
        VkPipelineLayout m_pipeLayoutPresent = VK_NULL_HANDLE;
        VkPipelineCache m_pipeCache = VK_NULL_HANDLE;

        VkShaderModule m_modMainVert = VK_NULL_HANDLE;
        VkShaderModule m_modMainFrag = VK_NULL_HANDLE;
        VkShaderModule m_modGtoAFrag = VK_NULL_HANDLE;
        VkShaderModule m_modClutL2lFrag = VK_NULL_HANDLE;
        VkShaderModule m_modPresentVert = VK_NULL_HANDLE;
        VkShaderModule m_modPresentFrag = VK_NULL_HANDLE;

        VkPipeline m_pipeGtoA = VK_NULL_HANDLE;
        VkPipeline m_pipeClutL2l = VK_NULL_HANDLE;
        VkPipeline m_pipePresentCas = VK_NULL_HANDLE;
        std::unordered_map<uint64_t, VkPipeline> m_mainPipelines;

        uint32_t m_presentedFramesAccum = 0u;
        VkSampler m_samplers[2][2][2]{};
        VkSampler m_anisoSamplers[4][2][2]{};
        bool m_anisoSupported = false;
        float m_maxAniso = 1.0f;
        VkGraphicsConfig m_gfxConfig{};

        std::array<VkCommandPool, kMaxFramesInFlight> m_cmdPools{};
        std::array<VkCommandBuffer, kMaxFramesInFlight> m_cmdBufs{};
        std::array<VkSemaphore, kMaxFramesInFlight> m_imageAvailSems{};
        std::array<VkFence, kMaxFramesInFlight> m_inFlightFences{};
        std::array<VkDescriptorPool, kMaxFramesInFlight> m_descPools{};
        std::array<std::vector<VkDescriptorPool>, kMaxFramesInFlight> m_overflowPools{};
        std::array<std::unordered_map<DescKey, VkDescriptorSet, DescKeyHash>, kMaxFramesInFlight> m_frameDescCache{};
        std::vector<GpuVertex> m_batchVerts;
        std::vector<GpuVertex> m_staticScaledVerts;
        std::array<VkBuf, kMaxFramesInFlight> m_vboRings{};
        std::array<VkBuf, kMaxFramesInFlight> m_stagingRings{};
        std::array<std::vector<TrashItem>, kMaxFramesInFlight> m_trash{};
        std::array<std::vector<VkTex>, kMaxFramesInFlight> m_recycleTrash{};
        std::unordered_map<uint32_t, std::vector<VkTex>> m_freeTexPool;
        uint32_t m_freeTexPoolTotal = 0u;
        std::vector<MemSlab> m_texSlabs;
        VkBuf m_readbackBuf{};

        uint32_t m_frameIndex = 0u;
        uint32_t m_activeFi = 0u;
        VkCommandBuffer m_activeCmd = VK_NULL_HANDLE;
        bool m_oneShotMode = false;
        bool m_rpActive = false;
        VkImage m_rpCurColor = VK_NULL_HANDLE;
        VkImage m_rpCurDepth = VK_NULL_HANDLE;
        bool m_rpStateValid = false;
        VkPipeline m_rpBoundPipe = VK_NULL_HANDLE;
        VkDescriptorSet m_rpBoundDesc = VK_NULL_HANDLE;
        VkBuffer m_rpBoundVbo = VK_NULL_HANDLE;
        uint32_t m_rpVpW = 0u, m_rpVpH = 0u;
        uint32_t m_rpScX0 = 0u, m_rpScY0 = 0u, m_rpScX1 = 0u, m_rpScY1 = 0u;
        float m_rpBlendAlpha = -1.0f;
        uint64_t m_lastPipeKey = UINT64_MAX;
        VkPipeline m_lastPipe = VK_NULL_HANDLE;

#if defined(PS2X_ENABLE_DEBUG_UI)
        VkDescriptorPool m_imguiDescPool = VK_NULL_HANDLE;
        bool m_imguiReady = false;
        ImFont *m_uiFont = nullptr;
#endif

        // Shared with gameThread under m_queueMutex
        mutable std::mutex m_queueMutex;
        std::condition_variable m_queueCv;
        std::atomic<bool> m_shuttingDown{false};
        uint8_t *m_vram = nullptr;
        uint32_t m_vramSize = 0u;
        std::array<uint16_t, 512> m_clut{};
        std::array<uint32_t, 2> m_clutCbp{};
        uint64_t m_clutGen = 1u;
        PalCacheKey m_lastPalCacheKey{};
        uint32_t m_lastPalOffset = UINT32_MAX;
        uint64_t m_lastPalHash = 0u;
        GSTransferCommand m_transfer{};
        GSTransferSnapshot m_transferState{};
        std::vector<uint8_t> m_pendingUploadBytes;
        std::vector<uint8_t> m_localToHostBuffer;
        size_t m_localToHostReadPos = 0u;
        GSPresentationRequest m_pendingPresentRequest{};
        uint64_t m_lastVsyncTick = 0u;

        std::deque<CompletedFrame> m_completedFrames;
        std::vector<CompletedFrame> m_freeFrames;
        std::vector<Cmd> m_prodCmds;
        std::vector<GSVertex> m_prodVertArena;
        std::vector<uint8_t> m_prodUploadArena;
        std::vector<uint32_t> m_prodPalArena;
        bool m_seenDisplayFlip = false;
        bool m_hasLatchedFlipRegs = false;
        uint64_t m_latchedPmode = 0u;
        uint64_t m_latchedDispfb1 = 0u;
        uint64_t m_latchedDisplay1 = 0u;
        uint64_t m_latchedDispfb2 = 0u;
        uint64_t m_latchedDisplay2 = 0u;
        uint64_t m_lastQueuedDispfb1 = UINT64_MAX;

        bool m_hasCachedDisplayRt = false;
        uint32_t m_cachedDisplayFbpBlock = 0u;
        uint32_t m_cachedDisplayTexW = 0u;
        uint32_t m_cachedDisplayTexH = 0u;
        uint32_t m_cachedDisplayW = 0u;
        uint32_t m_cachedDisplayH = 0u;

        // Main thread only
        std::vector<uint8_t> m_vkVram;
        std::array<uint64_t, 512> m_vkPageGen{};
        std::array<uint64_t, 512> m_vkPageUploadSeq{};
        std::array<uint64_t, 512> m_vkDirectUploadSeq{};
        std::array<uint32_t, 512> m_vkPageRtOwner{};
        std::array<uint64_t, 512> m_vkPageRtSeq{};
        bool m_scratchValid = false;
        VkImage m_scratchRtImg = VK_NULL_HANDLE;
        int32_t m_scratchX0 = 0, m_scratchY0 = 0, m_scratchX1 = 0, m_scratchY1 = 0;
        bool m_scratchAlphaValid = false;
        VkImage m_scratchAlphaRtImg = VK_NULL_HANDLE;
        uint8_t m_scratchAlphaDirtyMask = 0u;
        uint64_t m_seq = 1u;
        std::unordered_map<FbKey, VkFramebuffer, FbKeyHash> m_offscreenFbs;
        std::unordered_map<uint32_t, RenderTarget> m_renderTargets;
        std::unordered_map<uint64_t, DepthTarget> m_depthTargets;
        std::unordered_map<TexCacheKey, TexCacheEntry, TexCacheKeyHash> m_texCache;
        std::unordered_map<TexHashKey, TexHashEntry, TexHashKeyHash> m_texByHash;
        std::unordered_map<uint32_t, GpuL2lEntry> m_gpuL2l;
        std::unordered_map<uint32_t, UploadSlot> m_uploadSlots;
        std::vector<uint32_t> m_decodeBuf;
        std::array<VkTex, 9> m_kbmPromptTex{};
        std::array<uint64_t, 9> m_kbmPromptStateHash{};
        std::vector<uint32_t> m_kbmPromptPixels;

        uint32_t m_curFrameBatches = 0u;
        uint32_t m_curFrameVerts = 0u;
        uint32_t m_lastFrameBatches = 0u;
        uint32_t m_lastFrameVerts = 0u;
        double m_lastFrameRenderMs = 0.0;
        float m_lastPresentX = 0.0f;
        float m_lastPresentY = 0.0f;
        float m_lastPresentW = 1280.0f;
        float m_lastPresentH = 720.0f;

        VkTex m_scratchTex{};
        VkTex m_subRtTex{};
        VkTex m_stagingTex{};
        VkTex m_readbackTex{};
        VkTex m_whiteTex{};
        VkTex m_clutTex{};

        // Real game frame & frametime telemetry (for reworked F3 HUD)
        std::atomic<uint32_t> m_realGameFramesAccum{0u};
        std::chrono::steady_clock::time_point m_lastRealFrameTp{};
        bool m_hasLastRealFrameTp = false;
        static constexpr size_t kFrameTimeHistCap = 120u;
        std::array<float, kFrameTimeHistCap> m_gameFrameTimesMs{};
        size_t m_gameFrameTimeHead = 0u;
        size_t m_gameFrameTimeCount = 0u;
    };
} // namespace ps2_vk

#endif // defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
