#pragma once

// OpenGL 3.3 Core Hardware GS Raster Backend (desktop Windows)
// Included solely from ps2_runtime.cpp (not a PCH header) for fast incremental builds.

#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)

#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_types.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace ps2_gl
{
    extern "C"
    {
        __declspec(dllimport) void *__stdcall GetModuleHandleA(const char *lpModuleName);
        __declspec(dllimport) void *__stdcall GetProcAddress(void *hModule, const char *lpProcName);
        __declspec(dllimport) void *__stdcall wglGetProcAddress(const char *lpszProc);
    }

    using GLenum = unsigned int;
    using GLboolean = unsigned char;
    using GLbitfield = unsigned int;
    using GLbyte = signed char;
    using GLshort = short;
    using GLint = int;
    using GLsizei = int;
    using GLubyte = unsigned char;
    using GLushort = unsigned short;
    using GLuint = unsigned int;
    using GLfloat = float;
    using GLdouble = double;
    using GLchar = char;
    using GLsizeiptr = ptrdiff_t;
    using GLintptr = ptrdiff_t;

    constexpr GLboolean kGL_FALSE = 0;
    constexpr GLboolean kGL_TRUE = 1;
    constexpr GLenum kGL_NO_ERROR = 0;
    constexpr GLenum kGL_POINTS = 0x0000;
    constexpr GLenum kGL_LINES = 0x0001;
    constexpr GLenum kGL_TRIANGLES = 0x0004;
    constexpr GLenum kGL_NEVER = 0x0200;
    constexpr GLenum kGL_LESS = 0x0201;
    constexpr GLenum kGL_EQUAL = 0x0202;
    constexpr GLenum kGL_LEQUAL = 0x0203;
    constexpr GLenum kGL_GREATER = 0x0204;
    constexpr GLenum kGL_NOTEQUAL = 0x0205;
    constexpr GLenum kGL_GEQUAL = 0x0206;
    constexpr GLenum kGL_ALWAYS = 0x0207;
    constexpr GLenum kGL_ZERO = 0;
    constexpr GLenum kGL_ONE = 1;
    constexpr GLenum kGL_SRC_COLOR = 0x0300;
    constexpr GLenum kGL_ONE_MINUS_SRC_COLOR = 0x0301;
    constexpr GLenum kGL_SRC_ALPHA = 0x0302;
    constexpr GLenum kGL_ONE_MINUS_SRC_ALPHA = 0x0303;
    constexpr GLenum kGL_DST_ALPHA = 0x0304;
    constexpr GLenum kGL_ONE_MINUS_DST_ALPHA = 0x0305;
    constexpr GLenum kGL_DST_COLOR = 0x0306;
    constexpr GLenum kGL_ONE_MINUS_DST_COLOR = 0x0307;
    constexpr GLenum kGL_CONSTANT_COLOR = 0x8001;
    constexpr GLenum kGL_ONE_MINUS_CONSTANT_COLOR = 0x8002;
    constexpr GLenum kGL_CONSTANT_ALPHA = 0x8003;
    constexpr GLenum kGL_ONE_MINUS_CONSTANT_ALPHA = 0x8004;
    constexpr GLenum kGL_SRC1_COLOR = 0x88F9;
    constexpr GLenum kGL_ONE_MINUS_SRC1_COLOR = 0x88FA;
    constexpr GLenum kGL_SRC1_ALPHA = 0x8589;
    constexpr GLenum kGL_ONE_MINUS_SRC1_ALPHA = 0x88FB;
    constexpr GLenum kGL_FUNC_ADD = 0x8006;
    constexpr GLenum kGL_FUNC_SUBTRACT = 0x800A;
    constexpr GLenum kGL_FUNC_REVERSE_SUBTRACT = 0x800B;
    constexpr GLenum kGL_CULL_FACE = 0x0B44;
    constexpr GLenum kGL_DEPTH_TEST = 0x0B71;
    constexpr GLenum kGL_SCISSOR_TEST = 0x0C11;
    constexpr GLenum kGL_BLEND = 0x0BE2;
    constexpr GLenum kGL_DITHER = 0x0BD0;
    constexpr GLenum kGL_TEXTURE_2D = 0x0DE1;
    constexpr GLenum kGL_UNSIGNED_BYTE = 0x1401;
    constexpr GLenum kGL_FLOAT = 0x1406;
    constexpr GLenum kGL_DEPTH_COMPONENT = 0x1902;
    constexpr GLenum kGL_RGBA = 0x1908;
    constexpr GLenum kGL_RGBA8 = 0x8058;
    constexpr GLenum kGL_DEPTH_COMPONENT32F = 0x8CAC;
    constexpr GLenum kGL_NEAREST = 0x2600;
    constexpr GLenum kGL_LINEAR = 0x2601;
    constexpr GLenum kGL_TEXTURE_MAG_FILTER = 0x2800;
    constexpr GLenum kGL_TEXTURE_MIN_FILTER = 0x2801;
    constexpr GLenum kGL_TEXTURE_WRAP_S = 0x2802;
    constexpr GLenum kGL_TEXTURE_WRAP_T = 0x2803;
    constexpr GLenum kGL_REPEAT = 0x2901;
    constexpr GLenum kGL_CLAMP_TO_EDGE = 0x812F;
    constexpr GLenum kGL_TEXTURE0 = 0x84C0;
    constexpr GLenum kGL_TEXTURE1 = 0x84C1;
    constexpr GLenum kGL_UNPACK_ALIGNMENT = 0x0CF5;
    constexpr GLenum kGL_PACK_ALIGNMENT = 0x0D05;
    constexpr GLenum kGL_ARRAY_BUFFER = 0x8892;
    constexpr GLenum kGL_STREAM_DRAW = 0x88E0;
    constexpr GLenum kGL_FRAGMENT_SHADER = 0x8B30;
    constexpr GLenum kGL_VERTEX_SHADER = 0x8B31;
    constexpr GLenum kGL_COMPILE_STATUS = 0x8B81;
    constexpr GLenum kGL_LINK_STATUS = 0x8B82;
    constexpr GLenum kGL_FRAMEBUFFER = 0x8D40;
    constexpr GLenum kGL_READ_FRAMEBUFFER = 0x8CA8;
    constexpr GLenum kGL_DRAW_FRAMEBUFFER = 0x8CA9;
    constexpr GLenum kGL_COLOR_ATTACHMENT0 = 0x8CE0;
    constexpr GLenum kGL_DEPTH_ATTACHMENT = 0x8D00;
    constexpr GLenum kGL_FRAMEBUFFER_COMPLETE = 0x8CD5;
    constexpr GLbitfield kGL_DEPTH_BUFFER_BIT = 0x00000100;
    constexpr GLbitfield kGL_COLOR_BUFFER_BIT = 0x00004000;
    constexpr GLenum kGL_RENDERER = 0x1F01;
    constexpr GLenum kGL_VERSION = 0x1F02;

    struct GlApi
    {
        bool loaded = false;

        void(__stdcall *Viewport)(GLint, GLint, GLsizei, GLsizei) = nullptr;
        void(__stdcall *Scissor)(GLint, GLint, GLsizei, GLsizei) = nullptr;
        void(__stdcall *Enable)(GLenum) = nullptr;
        void(__stdcall *Disable)(GLenum) = nullptr;
        void(__stdcall *ColorMask)(GLboolean, GLboolean, GLboolean, GLboolean) = nullptr;
        void(__stdcall *DepthMask)(GLboolean) = nullptr;
        void(__stdcall *DepthFunc)(GLenum) = nullptr;
        void(__stdcall *BlendFunc)(GLenum, GLenum) = nullptr;
        void(__stdcall *BlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum) = nullptr;
        void(__stdcall *BlendEquation)(GLenum) = nullptr;
        void(__stdcall *BlendEquationSeparate)(GLenum, GLenum) = nullptr;
        void(__stdcall *BlendColor)(GLfloat, GLfloat, GLfloat, GLfloat) = nullptr;
        void(__stdcall *ClearColor)(GLfloat, GLfloat, GLfloat, GLfloat) = nullptr;
        void(__stdcall *ClearDepth)(GLdouble) = nullptr;
        void(__stdcall *Clear)(GLbitfield) = nullptr;
        void(__stdcall *GenTextures)(GLsizei, GLuint *) = nullptr;
        void(__stdcall *DeleteTextures)(GLsizei, const GLuint *) = nullptr;
        void(__stdcall *BindTexture)(GLenum, GLuint) = nullptr;
        void(__stdcall *TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *) = nullptr;
        void(__stdcall *TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *) = nullptr;
        void(__stdcall *TexParameteri)(GLenum, GLenum, GLint) = nullptr;
        void(__stdcall *ActiveTexture)(GLenum) = nullptr;
        void(__stdcall *PixelStorei)(GLenum, GLint) = nullptr;
        void(__stdcall *ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *) = nullptr;
        void(__stdcall *GenFramebuffers)(GLsizei, GLuint *) = nullptr;
        void(__stdcall *DeleteFramebuffers)(GLsizei, const GLuint *) = nullptr;
        void(__stdcall *BindFramebuffer)(GLenum, GLuint) = nullptr;
        void(__stdcall *FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint) = nullptr;
        GLenum(__stdcall *CheckFramebufferStatus)(GLenum) = nullptr;
        void(__stdcall *BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum) = nullptr;
        void(__stdcall *GenBuffers)(GLsizei, GLuint *) = nullptr;
        void(__stdcall *DeleteBuffers)(GLsizei, const GLuint *) = nullptr;
        void(__stdcall *BindBuffer)(GLenum, GLuint) = nullptr;
        void(__stdcall *BufferData)(GLenum, GLsizeiptr, const void *, GLenum) = nullptr;
        void(__stdcall *BufferSubData)(GLenum, GLintptr, GLsizeiptr, const void *) = nullptr;
        void(__stdcall *GenVertexArrays)(GLsizei, GLuint *) = nullptr;
        void(__stdcall *DeleteVertexArrays)(GLsizei, const GLuint *) = nullptr;
        void(__stdcall *BindVertexArray)(GLuint) = nullptr;
        void(__stdcall *EnableVertexAttribArray)(GLuint) = nullptr;
        void(__stdcall *VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *) = nullptr;
        GLuint(__stdcall *CreateShader)(GLenum) = nullptr;
        void(__stdcall *ShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *) = nullptr;
        void(__stdcall *CompileShader)(GLuint) = nullptr;
        void(__stdcall *GetShaderiv)(GLuint, GLenum, GLint *) = nullptr;
        void(__stdcall *GetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *) = nullptr;
        GLuint(__stdcall *CreateProgram)(void) = nullptr;
        void(__stdcall *AttachShader)(GLuint, GLuint) = nullptr;
        void(__stdcall *LinkProgram)(GLuint) = nullptr;
        void(__stdcall *GetProgramiv)(GLuint, GLenum, GLint *) = nullptr;
        void(__stdcall *GetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *) = nullptr;
        void(__stdcall *DeleteShader)(GLuint) = nullptr;
        void(__stdcall *DeleteProgram)(GLuint) = nullptr;
        void(__stdcall *UseProgram)(GLuint) = nullptr;
        GLint(__stdcall *GetUniformLocation)(GLuint, const GLchar *) = nullptr;
        void(__stdcall *Uniform1i)(GLint, GLint) = nullptr;
        void(__stdcall *Uniform1f)(GLint, GLfloat) = nullptr;
        void(__stdcall *Uniform2f)(GLint, GLfloat, GLfloat) = nullptr;
        void(__stdcall *Uniform3f)(GLint, GLfloat, GLfloat, GLfloat) = nullptr;
        void(__stdcall *Uniform4f)(GLint, GLfloat, GLfloat, GLfloat, GLfloat) = nullptr;
        void(__stdcall *Uniform4i)(GLint, GLint, GLint, GLint, GLint) = nullptr;
        void(__stdcall *DrawArrays)(GLenum, GLint, GLsizei) = nullptr;
        GLenum(__stdcall *GetError)(void) = nullptr;
        const GLubyte *(__stdcall *GetString)(GLenum) = nullptr;

        bool load()
        {
            if (loaded)
                return true;
            void *gl32 = GetModuleHandleA("opengl32.dll");
            auto proc = [gl32](const char *name) -> void *
            {
                void *p = wglGetProcAddress(name);
                if (!p || p == reinterpret_cast<void *>(1) || p == reinterpret_cast<void *>(2) ||
                    p == reinterpret_cast<void *>(3) || p == reinterpret_cast<void *>(-1))
                {
                    p = gl32 ? GetProcAddress(gl32, name) : nullptr;
                }
                return p;
            };
#define LOAD_GL(fn)                                                \
    fn = reinterpret_cast<decltype(fn)>(proc("gl" #fn));           \
    if (!fn)                                                       \
    {                                                              \
        std::fprintf(stderr, "[GS:GL] Missing gl%s\n", #fn);       \
        return false;                                              \
    }
            LOAD_GL(Viewport);
            LOAD_GL(Scissor);
            LOAD_GL(Enable);
            LOAD_GL(Disable);
            LOAD_GL(ColorMask);
            LOAD_GL(DepthMask);
            LOAD_GL(DepthFunc);
            LOAD_GL(BlendFunc);
            LOAD_GL(BlendFuncSeparate);
            LOAD_GL(BlendEquation);
            LOAD_GL(BlendEquationSeparate);
            LOAD_GL(BlendColor);
            LOAD_GL(ClearColor);
            LOAD_GL(ClearDepth);
            LOAD_GL(Clear);
            LOAD_GL(GenTextures);
            LOAD_GL(DeleteTextures);
            LOAD_GL(BindTexture);
            LOAD_GL(TexImage2D);
            LOAD_GL(TexSubImage2D);
            LOAD_GL(TexParameteri);
            LOAD_GL(ActiveTexture);
            LOAD_GL(PixelStorei);
            LOAD_GL(ReadPixels);
            LOAD_GL(GenFramebuffers);
            LOAD_GL(DeleteFramebuffers);
            LOAD_GL(BindFramebuffer);
            LOAD_GL(FramebufferTexture2D);
            LOAD_GL(CheckFramebufferStatus);
            LOAD_GL(BlitFramebuffer);
            LOAD_GL(GenBuffers);
            LOAD_GL(DeleteBuffers);
            LOAD_GL(BindBuffer);
            LOAD_GL(BufferData);
            LOAD_GL(BufferSubData);
            LOAD_GL(GenVertexArrays);
            LOAD_GL(DeleteVertexArrays);
            LOAD_GL(BindVertexArray);
            LOAD_GL(EnableVertexAttribArray);
            LOAD_GL(VertexAttribPointer);
            LOAD_GL(CreateShader);
            LOAD_GL(ShaderSource);
            LOAD_GL(CompileShader);
            LOAD_GL(GetShaderiv);
            LOAD_GL(GetShaderInfoLog);
            LOAD_GL(CreateProgram);
            LOAD_GL(AttachShader);
            LOAD_GL(LinkProgram);
            LOAD_GL(GetProgramiv);
            LOAD_GL(GetProgramInfoLog);
            LOAD_GL(DeleteShader);
            LOAD_GL(DeleteProgram);
            LOAD_GL(UseProgram);
            LOAD_GL(GetUniformLocation);
            LOAD_GL(Uniform1i);
            LOAD_GL(Uniform1f);
            LOAD_GL(Uniform2f);
            LOAD_GL(Uniform3f);
            LOAD_GL(Uniform4f);
            LOAD_GL(Uniform4i);
            LOAD_GL(DrawArrays);
            LOAD_GL(GetError);
            LOAD_GL(GetString);
#undef LOAD_GL
            loaded = true;
            return true;
        }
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
        if ((idx & 0x18u) == 0x08u)
            return idx + 8u;
        if ((idx & 0x18u) == 0x10u)
            return idx - 8u;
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

    inline uint32_t applyTexaGl(const GSTexaReg &texa, uint8_t psm, uint32_t rgba)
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

    struct GlPresentResult
    {
        GLuint textureId = 0;
        uint32_t texWidth = 0;
        uint32_t texHeight = 0;
        uint32_t displayWidth = 0;
        uint32_t displayHeight = 0;
        uint32_t scale = 1;
        bool valid = false;
    };

    class GSGlBackend final : public GSRasterBackend
    {
    public:
        explicit GSGlBackend(int internalScale = 3)
            : m_scale(std::clamp(internalScale, 1, 4))
        {
            m_tables.init();
        }

        ~GSGlBackend() override
        {
            shutdownGl();
        }

        bool initGl()
        {
            if (m_glReady)
                return true;
            if (!m_gl.load())
                return false;

            const char *renderer = reinterpret_cast<const char *>(m_gl.GetString(kGL_RENDERER));
            const char *version = reinterpret_cast<const char *>(m_gl.GetString(kGL_VERSION));
            std::printf("[GS:GL] Initialized OpenGL Hardware Backend: %s | %s | Scale=%dx\n",
                        renderer ? renderer : "unknown", version ? version : "unknown", m_scale);

            if (!compileShaders())
                return false;

            m_gl.GenVertexArrays(1, &m_vao);
            m_gl.GenBuffers(1, &m_vbo);
            m_gl.BindVertexArray(m_vao);
            m_gl.BindBuffer(kGL_ARRAY_BUFFER, m_vbo);
            m_vboCapacityVerts = 65536;
            m_gl.BufferData(kGL_ARRAY_BUFFER, static_cast<GLsizeiptr>(m_vboCapacityVerts * sizeof(GpuVertex)), nullptr, kGL_STREAM_DRAW);

            // GpuVertex layout: pos(3f), stq(3f), color(4f), fog(1f) = 11 floats = 44 bytes
            constexpr GLsizei stride = static_cast<GLsizei>(sizeof(GpuVertex));
            m_gl.EnableVertexAttribArray(0);
            m_gl.VertexAttribPointer(0, 3, kGL_FLOAT, kGL_FALSE, stride, reinterpret_cast<const void *>(offsetof(GpuVertex, x)));
            m_gl.EnableVertexAttribArray(1);
            m_gl.VertexAttribPointer(1, 3, kGL_FLOAT, kGL_FALSE, stride, reinterpret_cast<const void *>(offsetof(GpuVertex, s)));
            m_gl.EnableVertexAttribArray(2);
            m_gl.VertexAttribPointer(2, 4, kGL_FLOAT, kGL_FALSE, stride, reinterpret_cast<const void *>(offsetof(GpuVertex, r)));
            m_gl.EnableVertexAttribArray(3);
            m_gl.VertexAttribPointer(3, 1, kGL_FLOAT, kGL_FALSE, stride, reinterpret_cast<const void *>(offsetof(GpuVertex, fog)));

            m_gl.BindVertexArray(0);
            m_gl.BindBuffer(kGL_ARRAY_BUFFER, 0);

            m_gl.GenFramebuffers(1, &m_workFbo);
            m_gl.GenFramebuffers(1, &m_scratchFbo);
            m_gl.GenFramebuffers(1, &m_readbackFbo);

            // 1x1 white fallback texture
            m_gl.GenTextures(1, &m_whiteTex);
            m_gl.BindTexture(kGL_TEXTURE_2D, m_whiteTex);
            const uint32_t whitePx = 0x80FFFFFFu;
            m_gl.TexImage2D(kGL_TEXTURE_2D, 0, kGL_RGBA8, 1, 1, 0, kGL_RGBA, kGL_UNSIGNED_BYTE, &whitePx);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MIN_FILTER, kGL_NEAREST);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MAG_FILTER, kGL_NEAREST);

            // 256x1 CLUT texture for GPU-only L2L shadow/paletted texture resolution
            m_gl.GenTextures(1, &m_clutTex);
            m_gl.BindTexture(kGL_TEXTURE_2D, m_clutTex);
            m_gl.TexImage2D(kGL_TEXTURE_2D, 0, kGL_RGBA8, 256, 1, 0, kGL_RGBA, kGL_UNSIGNED_BYTE, nullptr);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MIN_FILTER, kGL_NEAREST);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MAG_FILTER, kGL_NEAREST);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_WRAP_S, kGL_CLAMP_TO_EDGE);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_WRAP_T, kGL_CLAMP_TO_EDGE);
            m_gl.BindTexture(kGL_TEXTURE_2D, 0);

            m_glReady = true;
            return true;
        }

        void shutdownGl()
        {
            if (!m_glReady)
                return;
            for (auto &kv : m_renderTargets)
            {
                if (kv.second.colorTex)
                    m_gl.DeleteTextures(1, &kv.second.colorTex);
            }
            m_renderTargets.clear();
            for (auto &kv : m_depthTargets)
            {
                if (kv.second.depthTex)
                    m_gl.DeleteTextures(1, &kv.second.depthTex);
            }
            m_depthTargets.clear();
            for (auto &kv : m_texCache)
            {
                if (kv.second.texId)
                    m_gl.DeleteTextures(1, &kv.second.texId);
            }
            m_texCache.clear();
            for (auto &kv : m_texByHash)
            {
                if (kv.second.texId)
                    m_gl.DeleteTextures(1, &kv.second.texId);
            }
            m_texByHash.clear();
            for (auto &kv : m_gpuL2l)
            {
                if (kv.second.srcTex)
                    m_gl.DeleteTextures(1, &kv.second.srcTex);
                if (kv.second.resolvedTex)
                    m_gl.DeleteTextures(1, &kv.second.resolvedTex);
            }
            m_gpuL2l.clear();
            m_uploadSlots.clear();
            if (m_scratchTex)
                m_gl.DeleteTextures(1, &m_scratchTex);
            if (m_stagingTex)
                m_gl.DeleteTextures(1, &m_stagingTex);
            if (m_readbackTex)
                m_gl.DeleteTextures(1, &m_readbackTex);
            if (m_whiteTex)
                m_gl.DeleteTextures(1, &m_whiteTex);
            if (m_clutTex)
                m_gl.DeleteTextures(1, &m_clutTex);
            if (m_workFbo)
                m_gl.DeleteFramebuffers(1, &m_workFbo);
            if (m_scratchFbo)
                m_gl.DeleteFramebuffers(1, &m_scratchFbo);
            if (m_readbackFbo)
                m_gl.DeleteFramebuffers(1, &m_readbackFbo);
            if (m_vbo)
                m_gl.DeleteBuffers(1, &m_vbo);
            if (m_vao)
                m_gl.DeleteVertexArrays(1, &m_vao);
            if (m_progMain)
                m_gl.DeleteProgram(m_progMain);
            if (m_progGtoA)
                m_gl.DeleteProgram(m_progGtoA);
            if (m_progClutL2l)
                m_gl.DeleteProgram(m_progClutL2l);
            m_scratchTex = m_stagingTex = m_readbackTex = m_whiteTex = m_clutTex = 0;
            m_workFbo = m_scratchFbo = m_readbackFbo = m_vbo = m_vao = 0;
            m_progMain = m_progGtoA = m_progClutL2l = 0;
            m_glReady = false;
        }

        int internalScale() const { return m_scale; }
        void setHostViewport(int w, int h) { m_hostVpW = w; m_hostVpH = h; }

        // =========================================================================
        // GSRasterBackend interface (called primarily from gameThread)
        // =========================================================================

        void Initialize(uint8_t *vram, uint32_t vramSize) override
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_vram = vram;
            m_vramSize = vramSize;
            m_glVram.assign(vramSize, 0u);
            if (vram && vramSize)
                std::memcpy(m_glVram.data(), vram, vramSize);
            m_clut.fill(0u);
            m_clutCbp.fill(0u);
            m_clutGen = 1u;
            m_completedFrames.clear();
            m_prodCmds.clear();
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
            m_glPageGen.fill(1u);
            m_glPageUploadSeq.fill(0u);
            m_glDirectUploadSeq.fill(0u);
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

            uint32_t palOffset = UINT32_MAX;
            uint64_t palHash = 0u;
            const auto &tex0 = batch.state.context.tex0;
            if (batch.state.prim.tme && (isFourBitPsm(tex0.psm) || isEightBitPsm(tex0.psm)))
            {
                PalCacheKey key{m_clutGen, tex0.psm, tex0.cpsm, tex0.csm, tex0.csa,
                                batch.state.texa.ta0, batch.state.texa.ta1, batch.state.texa.aem ? 1u : 0u};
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
                        const uint32_t c = lookupClutCpu(batch.state, static_cast<uint8_t>(i), tex0.cpsm, tex0.csm, tex0.csa, tex0.psm);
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

            Cmd cmd{};
            cmd.type = CmdType::Draw;
            cmd.batch = batch;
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
                // Apply on shadow VRAM for small CLUT consistency AND queue for GL thread!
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

            if (m_transferState.totalPixels <= 65536u)
            {
                // Keep shadow m_vram accurate for all CLUTs and textures; only skip giant FMV frames (>65k px)!
                applyUploadChunkOnBuffer(m_vram, m_transfer, m_transferState, data, sizeBytes);
            }
            else
            {
                // Large texture/FMV upload: skip CPU swizzle on gameThread! GL thread handles linear/dedup/swizzle!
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

        // Called on gameThread when guest flips DISPFB1/DISPFB2: atomically publishes a complete frame!
        void onDisplayFlipFromGameThread(uint64_t pmode, uint64_t dispfb1, uint64_t display1, uint64_t dispfb2, uint64_t display2)
        {
            flushPendingUploadToProd();
            m_seenDisplayFlip = true;
            std::lock_guard<std::mutex> lock(m_queueMutex);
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
            else
            {
                CompletedFrame f{};
                if (!m_freeFrames.empty())
                {
                    f = std::move(m_freeFrames.back());
                    m_freeFrames.pop_back();
                    f.cmds.clear();
                    f.uploadArena.clear();
                    f.palArena.clear();
                }
                f.cmds.swap(m_prodCmds);
                f.uploadArena.swap(m_prodUploadArena);
                f.palArena.swap(m_prodPalArena);
                f.hasFlipRegs = true;
                f.pmode = pmode;
                f.dispfb1 = dispfb1;
                f.display1 = display1;
                f.dispfb2 = dispfb2;
                f.display2 = display2;
                m_completedFrames.push_back(std::move(f));
            }
            m_lastPalOffset = UINT32_MAX;
        }

        void Flush() override
        {
            // Keep commands batched atomically until display flip (or boot Finish)!
        }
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
            // Called on the main GL thread via GS::latchHostPresentationFrame().
            // Drains only COMPLETED frames on the GPU so half-drawn frames are never presented!
            m_lastPresentResult = drainAndPresentGl(request);
            return {};
        }

        const GlPresentResult &lastPresentResult() const { return m_lastPresentResult; }

        bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
        {
            flushPendingUploadToProd();
            Cmd cmd{};
            cmd.type = CmdType::Clear;
            cmd.batch.state.context = context;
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
        // Main-Thread Save/Load State Support (called while EE thread is paused)
        // =========================================================================

        struct GlSavedState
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

        void saveStateOnGlThread(GlSavedState &out)
        {
            out = {};
            if (!m_glReady)
            {
                if (m_vram && m_vramSize > 0u)
                    out.vram.assign(m_vram, m_vram + m_vramSize);
                return;
            }

            std::deque<CompletedFrame> frames;
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                frames.swap(m_completedFrames);
            }
            for (CompletedFrame &f : frames)
            {
                if (!f.cmds.empty())
                    executeCommandsOnGl(f.cmds, f.uploadArena, f.palArena);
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
                executeCommandsOnGl(m_prodCmds, m_prodUploadArena, m_prodPalArena);
                m_prodCmds.clear();
                m_prodUploadArena.clear();
                m_prodPalArena.clear();
                m_lastPalOffset = UINT32_MAX;
                m_lastPalHash = 0u;
            }

            materializeLinearUploads(0u, 511u);

            // Read back any GPU render targets newer than VRAM (sorted oldest->newest) so VRAM is 100% self-contained!
            std::vector<const RenderTarget *> liveRts;
            liveRts.reserve(m_renderTargets.size());
            for (const auto &kv : m_renderTargets)
            {
                const RenderTarget &rt = kv.second;
                if (rt.lastGpuWriteSeq > 0u && rt.lastGpuWriteSeq > maxPageUploadSeq(rt.startPage, rt.endPage))
                    liveRts.push_back(&rt);
            }
            std::sort(liveRts.begin(), liveRts.end(), [](const RenderTarget *a, const RenderTarget *b) {
                return a->lastGpuWriteSeq < b->lastGpuWriteSeq;
            });
            for (const RenderTarget *rtPtr : liveRts)
            {
                const RenderTarget &rt = *rtPtr;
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
                readbackRtRegionToGlVram(rt, tr);
            }
            restoreRaylibGlState();

            out.vram = m_glVram;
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

        void loadStateOnGlThread(const GlSavedState &in)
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
            m_prodCmds.clear();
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
            if (!m_glReady)
                return;

            m_glVram = in.vram;
            if (m_glVram.size() < PS2_GS_VRAM_SIZE)
                m_glVram.resize(PS2_GS_VRAM_SIZE, 0u);

            for (auto &kv : m_renderTargets)
                if (kv.second.colorTex) m_gl.DeleteTextures(1, &kv.second.colorTex);
            m_renderTargets.clear();
            for (auto &kv : m_depthTargets)
                if (kv.second.depthTex) m_gl.DeleteTextures(1, &kv.second.depthTex);
            m_depthTargets.clear();
            for (auto &kv : m_texCache)
                if (kv.second.texId) m_gl.DeleteTextures(1, &kv.second.texId);
            m_texCache.clear();
            for (auto &kv : m_texByHash)
                if (kv.second.texId) m_gl.DeleteTextures(1, &kv.second.texId);
            m_texByHash.clear();
            for (auto &kv : m_gpuL2l)
            {
                if (kv.second.srcTex) m_gl.DeleteTextures(1, &kv.second.srcTex);
                if (kv.second.resolvedTex) m_gl.DeleteTextures(1, &kv.second.resolvedTex);
            }
            m_gpuL2l.clear();
            m_uploadSlots.clear();

            const uint64_t seq = ++m_seq;
            for (uint32_t p = 0u; p < 512u; ++p)
            {
                ++m_glPageGen[p];
                m_glPageUploadSeq[p] = seq;
                m_glDirectUploadSeq[p] = seq;
            }

            m_hasLatchedFlipRegs = in.hasLatchedFlipRegs;
            m_seenDisplayFlip = in.hasLatchedFlipRegs;
            m_latchedPmode = in.latchedPmode;
            m_latchedDispfb1 = in.latchedDispfb1;
            m_latchedDisplay1 = in.latchedDisplay1;
            m_latchedDispfb2 = in.latchedDispfb2;
            m_latchedDisplay2 = in.latchedDisplay2;
            m_lastVsyncTick = in.lastVsyncTick;
            m_lastPresentResult = {};
            restoreRaylibGlState();
        }

        // =========================================================================
        // Main-Thread OpenGL 3.3 Drain & Present
        // =========================================================================

        GlPresentResult drainAndPresentGl(const GSPresentationRequest &request)
        {
            GlPresentResult out{};
            if (!m_glReady)
                return out;

            // Pop ONLY completed frames under minimal O(1) lock!
            std::deque<CompletedFrame> frames;
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                frames.swap(m_completedFrames);
            }

            if (frames.empty() && m_lastPresentResult.valid)
            {
                return m_lastPresentResult;
            }

            for (CompletedFrame &f : frames)
            {
                if (!f.cmds.empty())
                {
                    m_lastVsyncTick = request.vsyncTick;
                    executeCommandsOnGl(f.cmds, f.uploadArena, f.palArena);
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
            // Recycle completed frame buffers back to gameThread to avoid per-frame multi-MB allocations!
            if (!frames.empty())
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                for (CompletedFrame &f : frames)
                {
                    if (m_freeFrames.size() < 4u)
                    {
                        f.cmds.clear();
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

            // Determine displayed buffer from latched PMODE / DISPFB1 / DISPFB2 / DISPLAY1 / DISPLAY2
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
                fbpBlock = sel.fbp; // preferredSource.fbp is already in blocks!
            }
            if (sel.fbw == 0u)
                sel.fbw = std::max<uint32_t>(1u, (dispW + 63u) / 64u);

            RenderTarget &rt = getOrCreateRenderTarget(fbpBlock, sel.fbw * 64u, std::max<uint32_t>(dispH, 448u), sel.psm);
            // If CPU uploaded directly to this display buffer (e.g. FMV or splash screen) more recently than GPU drew to it, upload VRAM -> FBO!
            if (isVramNewerThanRt(rt))
            {
                uploadVramToRenderTarget(rt, dispW, dispH, sel.fbw);
            }

            restoreRaylibGlState();

            out.textureId = rt.colorTex;
            out.texWidth = rt.width * static_cast<uint32_t>(m_scale);
            out.texHeight = rt.height * static_cast<uint32_t>(m_scale);
            out.displayWidth = std::min<uint32_t>(dispW, rt.width) * static_cast<uint32_t>(m_scale);
            out.displayHeight = std::min<uint32_t>(dispH, rt.height) * static_cast<uint32_t>(m_scale);
            out.scale = static_cast<uint32_t>(m_scale);
            out.valid = (rt.colorTex != 0u);
            return out;
        }

    private:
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
            GSPrimitiveBatch batch{};
            GSTransferCommand transfer{};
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

        struct RenderTarget
        {
            uint32_t fbpBlock = 0u;
            uint32_t fbw = 0u;
            uint32_t width = 0u;   // native PS2 pixels
            uint32_t height = 0u;  // native PS2 pixels
            uint8_t psm = GS_PSM_CT32;
            GLuint colorTex = 0u;
            uint32_t startPage = 0u;
            uint32_t endPage = 0u;
            uint32_t maxWrittenY = 0u;
            uint64_t lastGpuWriteSeq = 0u;
            uint64_t lastCpuSyncSeq = 0u;
            bool gToADoneThisPass = false;
        };

        struct DepthTarget
        {
            uint32_t zbpBlock = 0u;
            uint32_t width = 0u;
            uint32_t height = 0u;
            GLuint depthTex = 0u;
        };

        struct GpuL2lEntry
        {
            GLuint srcTex = 0u;
            GLuint resolvedTex = 0u;
            uint32_t w = 0u;
            uint32_t h = 0u;
            uint32_t texW = 0u;
            uint32_t texH = 0u;
            uint8_t spsm = 0u;
            uint8_t dpsm = 0u;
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
            GLuint texId = 0u;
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
            GLuint texId = 0u;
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
            uint64_t contentHash = 0u;
            uint64_t seq = 0u;
            bool swizzled = false;
            std::vector<uint8_t> linearBytes;
        };

        struct CompletedFrame
        {
            std::vector<Cmd> cmds;
            std::vector<uint8_t> uploadArena;
            std::vector<uint32_t> palArena;
            bool hasFlipRegs = false;
            uint64_t pmode = 0u;
            uint64_t dispfb1 = 0u;
            uint64_t display1 = 0u;
            uint64_t dispfb2 = 0u;
            uint64_t display2 = 0u;
        };

        void commitProducerFrameNoFlip()
        {
            flushPendingUploadToProd();
            if (m_prodCmds.empty())
                return;
            std::lock_guard<std::mutex> lock(m_queueMutex);
            CompletedFrame f{};
            f.cmds.swap(m_prodCmds);
            f.uploadArena.swap(m_prodUploadArena);
            f.palArena.swap(m_prodPalArena);
            m_completedFrames.push_back(std::move(f));
            m_lastPalOffset = UINT32_MAX;
        }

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
            uint8_t primKind = 0u; // 0=tri/sprite, 1=line, 2=point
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
                return applyTexaGl(state.texa, cpsm, raw);
            }
            case GS_PSM_CT24:
            {
                const uint32_t raw = static_cast<uint32_t>(m_clut[clutIdx]) | (static_cast<uint32_t>(m_clut[clutIdx + 256u]) << 16u);
                return applyTexaGl(state.texa, cpsm, raw & 0x00FFFFFFu);
            }
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
                return applyTexaGl(state.texa, cpsm, rgba5551To8888(m_clut[clutIdx]));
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
            const uint32_t dsay = tr.trxpos.dsay;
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
        // OpenGL 3.3 Shaders & Resource Management (Main GL Thread ONLY)
        // =========================================================================

        GLuint compileShader(GLenum type, const char *src)
        {
            GLuint s = m_gl.CreateShader(type);
            m_gl.ShaderSource(s, 1, &src, nullptr);
            m_gl.CompileShader(s);
            GLint ok = 0;
            m_gl.GetShaderiv(s, kGL_COMPILE_STATUS, &ok);
            if (!ok)
            {
                char log[1024]{};
                m_gl.GetShaderInfoLog(s, sizeof(log) - 1, nullptr, log);
                std::fprintf(stderr, "[GS:GL] Shader compile error: %s\n", log);
                m_gl.DeleteShader(s);
                return 0;
            }
            return s;
        }

        bool compileShaders()
        {
            static const char *kMainVS = R"GLSL(
#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aStq;
layout(location = 2) in vec4 aCol;
layout(location = 3) in float aFog;

uniform float uZBias;

out vec3 vStq;
out vec4 vCol;
out float vFog;

void main()
{
    gl_Position = vec4(aPos.x, aPos.y, min(aPos.z + uZBias, 1.0), 1.0);
    vStq = aStq;
    vCol = aCol;
    vFog = aFog;
}
)GLSL";

            static const char *kMainFS = R"GLSL(
#version 330 core
in vec3 vStq;
in vec4 vCol;
in float vFog;

uniform sampler2D uTex;
uniform sampler2D uDstTex;
uniform int uDate;
uniform int uDatm;
uniform int uTme;
uniform int uTfx;
uniform int uTcc;
uniform int uFge;
uniform vec3 uFogCol;
uniform int uAte;
uniform int uAtst;
uniform float uAref;
uniform int uAteInvert;
uniform int uFba;
uniform int uWrapU;
uniform int uWrapV;
uniform vec4 uClampRegion; // minU, maxU, minV, maxV (in texels)
uniform vec2 uTexSize;     // logical PS2 texW, texH
uniform vec2 uUvScale;     // texW / rtW, texH / rtH (1,1 for normal textures)
uniform int uBlendMode;    // 0=normal, 1=mulDstBySrcAlpha(0x89), 2=addDstByFix(0x69), 3=scaleRgbBySrcAlpha(0x48 hi), 4=exactShaderBlend
uniform float uFixAlpha;
uniform int uPabe;
uniform ivec4 uAlphaAbcd;  // a, b, c, d for exact shader blend (mode 4)

layout(location = 0, index = 0) out vec4 oColor;
layout(location = 0, index = 1) out vec4 oBlend;

float wrapCoord(float c, float sz, int mode, float rMin, float rMax)
{
    if (mode == 0) return fract(c / sz) * sz;
    if (mode == 1) return clamp(c, 0.5, sz - 0.5);
    if (mode == 2) return clamp(c, rMin + 0.5, rMax + 0.5);
    // mode == 3: REGION_REPEAT: (c & min) | max (approx)
    float m = max(rMin + 1.0, 1.0);
    return mod(c, m) + rMax;
}

void main()
{
    if (uDate != 0)
    {
        float dstA = texelFetch(uDstTex, ivec2(gl_FragCoord.xy), 0).a;
        bool dstBit = (dstA >= 127.5 / 255.0);
        if ((uDatm == 0 && dstBit) || (uDatm != 0 && !dstBit))
            discard;
    }

    vec4 col = vCol;
    if (uTme != 0)
    {
        float qSafe = (abs(vStq.z) < 1e-6) ? ((vStq.z < 0.0) ? -1e-6 : 1e-6) : vStq.z;
        vec2 texelPos = (vStq.xy / qSafe) * uTexSize;
        float u = wrapCoord(texelPos.x, uTexSize.x, uWrapU, uClampRegion.x, uClampRegion.y);
        float v = wrapCoord(texelPos.y, uTexSize.y, uWrapV, uClampRegion.z, uClampRegion.w);
        vec2 uv = (vec2(u, v) / uTexSize) * uUvScale;
        vec4 tex = texture(uTex, uv);

        vec3 vr = vCol.rgb * (255.0 / 128.0);
        float va = vCol.a * (255.0 / 128.0);
        if (uTfx == 0) // MODULATE
        {
            col.rgb = clamp(tex.rgb * vr, 0.0, 1.0);
            col.a = (uTcc != 0) ? clamp(tex.a * va, 0.0, 1.0) : vCol.a;
        }
        else if (uTfx == 1) // DECAL
        {
            col.rgb = tex.rgb;
            col.a = (uTcc != 0) ? tex.a : vCol.a;
        }
        else if (uTfx == 2) // HIGHLIGHT
        {
            col.rgb = clamp(tex.rgb * vr + vec3(vCol.a), 0.0, 1.0);
            col.a = (uTcc != 0) ? clamp(tex.a + vCol.a, 0.0, 1.0) : vCol.a;
        }
        else // HIGHLIGHT2
        {
            col.rgb = clamp(tex.rgb * vr + vec3(vCol.a), 0.0, 1.0);
            col.a = (uTcc != 0) ? tex.a : vCol.a;
        }
    }

    if (uFge != 0)
    {
        col.rgb = mix(uFogCol, col.rgb, clamp(vFog, 0.0, 1.0));
    }

    if (uAte != 0)
    {
        float a255 = floor(col.a * 255.0 + 0.5);
        bool pass = true;
        if (uAtst == 0) pass = false;
        else if (uAtst == 1) pass = true;
        else if (uAtst == 2) pass = (a255 < uAref);
        else if (uAtst == 3) pass = (a255 <= uAref);
        else if (uAtst == 4) pass = (a255 == uAref);
        else if (uAtst == 5) pass = (a255 >= uAref);
        else if (uAtst == 6) pass = (a255 > uAref);
        else if (uAtst == 7) pass = (a255 != uAref);
        if (uAteInvert != 0) pass = !pass;
        if (!pass) discard;
    }

    float ps2AlphaFactor = clamp(col.a * (255.0 / 128.0), 0.0, 2.0);
    if (uPabe != 0 && col.a < (127.5 / 255.0))
    {
        ps2AlphaFactor = 1.0;
    }

    float outA = col.a;
    if (uFba != 0)
    {
        int ai = int(floor(outA * 255.0 + 0.5)) | 128;
        outA = float(ai) / 255.0;
    }

    if (uBlendMode == 1) // 0x89: Cd * As / 128
    {
        oColor = vec4(vec3(clamp(ps2AlphaFactor, 0.0, 1.0)), outA);
        oBlend = vec4(1.0);
    }
    else if (uBlendMode == 2) // 0x69: Cd * (1 + FIX/128)
    {
        oColor = vec4(vec3(clamp(uFixAlpha, 0.0, 1.0)), outA);
        oBlend = vec4(1.0);
    }
    else if (uBlendMode == 3) // additive with As or FIX > 1.0 (premultiply)
    {
        oColor = vec4(clamp(col.rgb * ps2AlphaFactor, 0.0, 1.0), outA);
        oBlend = vec4(1.0);
    }
    else if (uBlendMode == 4) // exact PS2 ALPHA_1 equation in shader (handles Ad, 0x94, 0x58, and all 64 modes!)
    {
        vec4 dst = texelFetch(uDstTex, ivec2(gl_FragCoord.xy), 0);
        if (uPabe != 0 && col.a < (127.5 / 255.0))
        {
            oColor = vec4(col.rgb, outA);
        }
        else
        {
            vec3 cA = (uAlphaAbcd.x == 0) ? col.rgb : ((uAlphaAbcd.x == 1) ? dst.rgb : vec3(0.0));
            vec3 cB = (uAlphaAbcd.y == 0) ? col.rgb : ((uAlphaAbcd.y == 1) ? dst.rgb : vec3(0.0));
            float cC = (uAlphaAbcd.z == 0) ? ps2AlphaFactor
                     : ((uAlphaAbcd.z == 1) ? clamp(dst.a * (255.0 / 128.0), 0.0, 2.0) : uFixAlpha);
            vec3 cD = (uAlphaAbcd.w == 0) ? col.rgb : ((uAlphaAbcd.w == 1) ? dst.rgb : vec3(0.0));
            oColor = vec4(clamp((cA - cB) * cC + cD, 0.0, 1.0), outA);
        }
        oBlend = vec4(1.0);
    }
    else
    {
        oColor = vec4(col.rgb, outA);
        oBlend = vec4(0.0, 0.0, 0.0, clamp(ps2AlphaFactor, 0.0, 1.0));
    }
}
)GLSL";

            static const char *kGtoAFS = R"GLSL(
#version 330 core
in vec3 vStq;
uniform sampler2D uTex;
out vec4 oColor;
void main()
{
    vec4 s = texture(uTex, vStq.xy);
    oColor = vec4(0.0, 0.0, 0.0, s.g);
}
)GLSL";

            static const char *kClutL2lFS = R"GLSL(
#version 330 core
in vec3 vStq;
uniform sampler2D uTex;
uniform sampler2D uClut;
uniform int uMode;
out vec4 oColor;
void main()
{
    vec4 s = texture(uTex, vStq.xy);
    float a255 = floor(s.a * 255.0 + 0.5);
    if (uMode == 0)
        oColor = texture(uClut, vec2((a255 + 0.5) / 256.0, 0.5));
    else if (uMode == 1)
        oColor = texture(uClut, vec2((floor(a255 / 16.0) + 0.5) / 256.0, 0.5));
    else if (uMode == 2)
        oColor = texture(uClut, vec2((mod(a255, 16.0) + 0.5) / 256.0, 0.5));
    else
        oColor = vec4(s.a, s.a, s.a, s.a);
}
)GLSL";

            GLuint vs = compileShader(kGL_VERTEX_SHADER, kMainVS);
            GLuint fs = compileShader(kGL_FRAGMENT_SHADER, kMainFS);
            GLuint fsGtoA = compileShader(kGL_FRAGMENT_SHADER, kGtoAFS);
            GLuint fsClutL2l = compileShader(kGL_FRAGMENT_SHADER, kClutL2lFS);
            if (!vs || !fs || !fsGtoA || !fsClutL2l)
                return false;

            auto linkProg = [&](GLuint v, GLuint f) -> GLuint {
                GLuint p = m_gl.CreateProgram();
                m_gl.AttachShader(p, v);
                m_gl.AttachShader(p, f);
                m_gl.LinkProgram(p);
                GLint ok = 0;
                m_gl.GetProgramiv(p, kGL_LINK_STATUS, &ok);
                if (!ok)
                {
                    char log[1024]{};
                    m_gl.GetProgramInfoLog(p, sizeof(log) - 1, nullptr, log);
                    std::fprintf(stderr, "[GS:GL] Program link error: %s\n", log);
                    m_gl.DeleteProgram(p);
                    return 0;
                }
                return p;
            };

            m_progMain = linkProg(vs, fs);
            m_progGtoA = linkProg(vs, fsGtoA);
            m_progClutL2l = linkProg(vs, fsClutL2l);
            m_gl.DeleteShader(vs);
            m_gl.DeleteShader(fs);
            m_gl.DeleteShader(fsGtoA);
            m_gl.DeleteShader(fsClutL2l);
            if (!m_progMain || !m_progGtoA || !m_progClutL2l)
                return false;

            m_uTex = m_gl.GetUniformLocation(m_progMain, "uTex");
            m_uDstTex = m_gl.GetUniformLocation(m_progMain, "uDstTex");
            m_uDate = m_gl.GetUniformLocation(m_progMain, "uDate");
            m_uDatm = m_gl.GetUniformLocation(m_progMain, "uDatm");
            m_uTme = m_gl.GetUniformLocation(m_progMain, "uTme");
            m_uTfx = m_gl.GetUniformLocation(m_progMain, "uTfx");
            m_uTcc = m_gl.GetUniformLocation(m_progMain, "uTcc");
            m_uFge = m_gl.GetUniformLocation(m_progMain, "uFge");
            m_uFogCol = m_gl.GetUniformLocation(m_progMain, "uFogCol");
            m_uAte = m_gl.GetUniformLocation(m_progMain, "uAte");
            m_uAtst = m_gl.GetUniformLocation(m_progMain, "uAtst");
            m_uAref = m_gl.GetUniformLocation(m_progMain, "uAref");
            m_uAteInvert = m_gl.GetUniformLocation(m_progMain, "uAteInvert");
            m_uFba = m_gl.GetUniformLocation(m_progMain, "uFba");
            m_uWrapU = m_gl.GetUniformLocation(m_progMain, "uWrapU");
            m_uWrapV = m_gl.GetUniformLocation(m_progMain, "uWrapV");
            m_uClampRegion = m_gl.GetUniformLocation(m_progMain, "uClampRegion");
            m_uTexSize = m_gl.GetUniformLocation(m_progMain, "uTexSize");
            m_uUvScale = m_gl.GetUniformLocation(m_progMain, "uUvScale");
            m_uBlendMode = m_gl.GetUniformLocation(m_progMain, "uBlendMode");
            m_uFixAlpha = m_gl.GetUniformLocation(m_progMain, "uFixAlpha");
            m_uPabe = m_gl.GetUniformLocation(m_progMain, "uPabe");
            m_uAlphaAbcd = m_gl.GetUniformLocation(m_progMain, "uAlphaAbcd");
            m_uZBias = m_gl.GetUniformLocation(m_progMain, "uZBias");
            m_uGtoATex = m_gl.GetUniformLocation(m_progGtoA, "uTex");
            m_uClutL2lTex = m_gl.GetUniformLocation(m_progClutL2l, "uTex");
            m_uClutL2lClut = m_gl.GetUniformLocation(m_progClutL2l, "uClut");
            m_uClutL2lMode = m_gl.GetUniformLocation(m_progClutL2l, "uMode");
            return true;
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
                    return rt;
                // Recreate if fbw stride changed (e.g. boot 1024px VRAM clear -> 512px gameplay/FMV!)
                const uint32_t newW = reqW;
                const uint32_t newH = (rt.fbw == reqFbw) ? std::max(rt.height, allocH) : allocH;
                GLuint newTex = createColorTexture(newW * m_scale, newH * m_scale);
                if (rt.fbw == reqFbw)
                {
                    m_gl.BindFramebuffer(kGL_READ_FRAMEBUFFER, m_scratchFbo);
                    m_gl.FramebufferTexture2D(kGL_READ_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, rt.colorTex, 0);
                    m_gl.BindFramebuffer(kGL_DRAW_FRAMEBUFFER, m_workFbo);
                    m_gl.FramebufferTexture2D(kGL_DRAW_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, newTex, 0);
                    m_gl.FramebufferTexture2D(kGL_DRAW_FRAMEBUFFER, kGL_DEPTH_ATTACHMENT, kGL_TEXTURE_2D, 0, 0);
                    m_gl.Disable(kGL_SCISSOR_TEST);
                    m_gl.BlitFramebuffer(0, 0, rt.width * m_scale, rt.height * m_scale,
                                         0, 0, rt.width * m_scale, rt.height * m_scale,
                                         kGL_COLOR_BUFFER_BIT, kGL_NEAREST);
                }
                else
                {
                    m_gl.BindFramebuffer(kGL_FRAMEBUFFER, m_workFbo);
                    m_gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, newTex, 0);
                    m_gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_DEPTH_ATTACHMENT, kGL_TEXTURE_2D, 0, 0);
                    m_gl.Disable(kGL_SCISSOR_TEST);
                    m_gl.ColorMask(kGL_TRUE, kGL_TRUE, kGL_TRUE, kGL_TRUE);
                    m_gl.ClearColor(0.0f, 0.0f, 0.0f, 0.0f);
                    m_gl.Clear(kGL_COLOR_BUFFER_BIT);
                    rt.lastGpuWriteSeq = 0u;
                    rt.lastCpuSyncSeq = 0u;
                }
                m_gl.DeleteTextures(1, &rt.colorTex);
                rt.colorTex = newTex;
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
            rt.colorTex = createColorTexture(reqW * m_scale, allocH * m_scale);
            computePageBounds(fbpBlock, reqFbw, psm, pageH, rt.startPage, rt.endPage);

            // Clear newly allocated RT to black
            m_gl.BindFramebuffer(kGL_FRAMEBUFFER, m_workFbo);
            m_gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, rt.colorTex, 0);
            m_gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_DEPTH_ATTACHMENT, kGL_TEXTURE_2D, 0, 0);
            m_gl.Disable(kGL_SCISSOR_TEST);
            m_gl.ColorMask(kGL_TRUE, kGL_TRUE, kGL_TRUE, kGL_TRUE);
            m_gl.ClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            m_gl.Clear(kGL_COLOR_BUFFER_BIT);

            auto res = m_renderTargets.emplace(fbpBlock, rt);
            return res.first->second;
        }

        DepthTarget &getOrCreateDepthTarget(uint32_t zbpBlock, uint32_t reqW, uint32_t reqH)
        {
            const uint64_t key = (static_cast<uint64_t>(zbpBlock) << 32) | (static_cast<uint64_t>(reqW) << 16) | reqH;
            auto it = m_depthTargets.find(key);
            if (it != m_depthTargets.end())
                return it->second;

            DepthTarget dt{};
            dt.zbpBlock = zbpBlock;
            dt.width = reqW;
            dt.height = reqH;
            m_gl.GenTextures(1, &dt.depthTex);
            m_gl.BindTexture(kGL_TEXTURE_2D, dt.depthTex);
            m_gl.TexImage2D(kGL_TEXTURE_2D, 0, kGL_DEPTH_COMPONENT32F, reqW * m_scale, reqH * m_scale, 0, kGL_DEPTH_COMPONENT, kGL_FLOAT, nullptr);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MIN_FILTER, kGL_NEAREST);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MAG_FILTER, kGL_NEAREST);
            m_gl.BindTexture(kGL_TEXTURE_2D, 0);

            m_gl.BindFramebuffer(kGL_FRAMEBUFFER, m_workFbo);
            m_gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, 0, 0);
            m_gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_DEPTH_ATTACHMENT, kGL_TEXTURE_2D, dt.depthTex, 0);
            m_gl.Disable(kGL_SCISSOR_TEST);
            m_gl.DepthMask(kGL_TRUE);
            m_gl.ClearDepth(0.0);
            m_gl.Clear(kGL_DEPTH_BUFFER_BIT);

            auto res = m_depthTargets.emplace(key, dt);
            return res.first->second;
        }

        GLuint createColorTexture(uint32_t w, uint32_t h)
        {
            GLuint tex = 0;
            m_gl.GenTextures(1, &tex);
            m_gl.BindTexture(kGL_TEXTURE_2D, tex);
            m_gl.TexImage2D(kGL_TEXTURE_2D, 0, kGL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, kGL_RGBA, kGL_UNSIGNED_BYTE, nullptr);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MIN_FILTER, kGL_LINEAR);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MAG_FILTER, kGL_LINEAR);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_WRAP_S, kGL_CLAMP_TO_EDGE);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_WRAP_T, kGL_CLAMP_TO_EDGE);
            m_gl.BindTexture(kGL_TEXTURE_2D, 0);
            return tex;
        }

        void ensureScratchTexture(uint32_t w, uint32_t h)
        {
            if (m_scratchTex && m_scratchW == w && m_scratchH == h)
                return;
            if (m_scratchTex)
                m_gl.DeleteTextures(1, &m_scratchTex);
            m_scratchTex = createColorTexture(w, h);
            m_scratchW = w;
            m_scratchH = h;
        }

        bool isVramNewerThanRt(const RenderTarget &rt) const
        {
            const uint64_t directSeq = (rt.startPage < 512u) ? m_glDirectUploadSeq[rt.startPage] : 0u;
            return directSeq > rt.lastGpuWriteSeq && directSeq > rt.lastCpuSyncSeq;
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
                applyUploadChunkOnBuffer(m_glVram.data(), tr, st, slot.linearBytes.data(), static_cast<uint32_t>(slot.linearBytes.size()));
                slot.swizzled = true;
            }
        }

        uint64_t maxPageUploadSeq(uint32_t sp, uint32_t ep) const
        {
            uint64_t m = 0u;
            for (uint32_t p = sp; p <= ep && p < 512u; ++p)
                m = std::max(m, m_glPageUploadSeq[p]);
            return m;
        }

        void uploadVramToRenderTarget(RenderTarget &rt, uint32_t copyW, uint32_t copyH, uint32_t overrideFbw = 0u)
        {
            if (m_glVram.empty())
                return;
            copyW = std::min<uint32_t>(copyW, rt.width);
            copyH = std::min<uint32_t>(copyH, rt.height);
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
                            row[x] = GSMem::PixelStorageTraits<GSMem::C32>::Read(m_tables.c32, m_glVram.data(), rt.fbpBlock, fbw, x, y);
                    }
                    else if (rt.psm == GS_PSM_CT24)
                    {
                        for (uint32_t x = 0; x < copyW; ++x)
                            row[x] = (GSMem::PixelStorageTraits<GSMem::C32>::Read(m_tables.c32, m_glVram.data(), rt.fbpBlock, fbw, x, y) & 0x00FFFFFFu) | 0x80000000u;
                    }
                    else if (rt.psm == GS_PSM_CT16S)
                    {
                        for (uint32_t x = 0; x < copyW; ++x)
                            row[x] = rgba5551To8888(GSMem::PixelStorageTraits<GSMem::C16S>::Read(m_tables.c16s, m_glVram.data(), rt.fbpBlock, fbw, x, y));
                    }
                    else
                    {
                        for (uint32_t x = 0; x < copyW; ++x)
                            row[x] = rgba5551To8888(GSMem::PixelStorageTraits<GSMem::C16>::Read(m_tables.c16, m_glVram.data(), rt.fbpBlock, fbw, x, y));
                    }
                }
                uploadPtr = m_decodeBuf.data();
            }

            if (!m_stagingTex || m_stagingW != copyW || m_stagingH != copyH)
            {
                if (m_stagingTex)
                    m_gl.DeleteTextures(1, &m_stagingTex);
                m_stagingTex = createColorTexture(copyW, copyH);
                m_stagingW = copyW;
                m_stagingH = copyH;
            }
            m_gl.BindTexture(kGL_TEXTURE_2D, m_stagingTex);
            m_gl.PixelStorei(kGL_UNPACK_ALIGNMENT, 4);
            m_gl.TexSubImage2D(kGL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(copyW), static_cast<GLsizei>(copyH), kGL_RGBA, kGL_UNSIGNED_BYTE, uploadPtr);
            m_gl.BindTexture(kGL_TEXTURE_2D, 0);

            m_gl.BindFramebuffer(kGL_READ_FRAMEBUFFER, m_scratchFbo);
            m_gl.FramebufferTexture2D(kGL_READ_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, m_stagingTex, 0);
            m_gl.BindFramebuffer(kGL_DRAW_FRAMEBUFFER, m_workFbo);
            m_gl.FramebufferTexture2D(kGL_DRAW_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, rt.colorTex, 0);
            m_gl.FramebufferTexture2D(kGL_DRAW_FRAMEBUFFER, kGL_DEPTH_ATTACHMENT, kGL_TEXTURE_2D, 0, 0);
            m_gl.Disable(kGL_SCISSOR_TEST);
            m_gl.BlitFramebuffer(0, 0, static_cast<GLint>(copyW), static_cast<GLint>(copyH),
                                 0, 0, static_cast<GLint>(copyW * m_scale), static_cast<GLint>(copyH * m_scale),
                                 kGL_COLOR_BUFFER_BIT, kGL_LINEAR);
            rt.lastCpuSyncSeq = ++m_seq;
        }

        void readbackRtRegionToGlVram(const RenderTarget &rt, const GSTransferCommand &tr)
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

            // Downsample exact region to 1x readback texture
            if (!m_readbackTex || m_readbackW != cw || m_readbackH != ch)
            {
                if (m_readbackTex)
                    m_gl.DeleteTextures(1, &m_readbackTex);
                m_readbackTex = createColorTexture(cw, ch);
                m_readbackW = cw;
                m_readbackH = ch;
            }
            m_gl.BindFramebuffer(kGL_READ_FRAMEBUFFER, m_scratchFbo);
            m_gl.FramebufferTexture2D(kGL_READ_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, rt.colorTex, 0);
            m_gl.BindFramebuffer(kGL_DRAW_FRAMEBUFFER, m_readbackFbo);
            m_gl.FramebufferTexture2D(kGL_DRAW_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, m_readbackTex, 0);
            m_gl.Disable(kGL_SCISSOR_TEST);
            m_gl.BlitFramebuffer(static_cast<GLint>(sx0 * m_scale), static_cast<GLint>(sy0 * m_scale),
                                 static_cast<GLint>((sx0 + cw) * m_scale), static_cast<GLint>((sy0 + ch) * m_scale),
                                 0, 0, static_cast<GLint>(cw), static_cast<GLint>(ch),
                                 kGL_COLOR_BUFFER_BIT, kGL_LINEAR);

            m_decodeBuf.resize(static_cast<size_t>(cw) * ch);
            m_gl.BindFramebuffer(kGL_READ_FRAMEBUFFER, m_readbackFbo);
            m_gl.PixelStorei(kGL_PACK_ALIGNMENT, 4);
            m_gl.ReadPixels(0, 0, static_cast<GLsizei>(cw), static_cast<GLsizei>(ch), kGL_RGBA, kGL_UNSIGNED_BYTE, m_decodeBuf.data());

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
                    writeVramSwizzled(m_tables, m_glVram.data(), dpsm, tr.bitbltbuf.dbp, dbw,
                                      x + tr.trxpos.dsax, y + tr.trxpos.dsay, val);
                }
            }
        }

        bool blitRtRegionToGpuL2l(const RenderTarget &rt, const GSTransferCommand &tr, uint64_t seq)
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

            const uint32_t tw = cw * static_cast<uint32_t>(m_scale);
            const uint32_t th = ch * static_cast<uint32_t>(m_scale);
            GpuL2lEntry &e = m_gpuL2l[tr.bitbltbuf.dbp];
            if (!e.srcTex || e.texW != tw || e.texH != th)
            {
                if (e.srcTex)
                    m_gl.DeleteTextures(1, &e.srcTex);
                if (e.resolvedTex)
                    m_gl.DeleteTextures(1, &e.resolvedTex);
                e.srcTex = createColorTexture(tw, th);
                e.resolvedTex = createColorTexture(tw, th);
                e.texW = tw;
                e.texH = th;
            }
            e.w = cw;
            e.h = ch;
            e.spsm = tr.bitbltbuf.spsm;
            e.dpsm = tr.bitbltbuf.dpsm;
            e.seq = seq;

            m_gl.BindFramebuffer(kGL_READ_FRAMEBUFFER, m_scratchFbo);
            m_gl.FramebufferTexture2D(kGL_READ_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, rt.colorTex, 0);
            m_gl.BindFramebuffer(kGL_DRAW_FRAMEBUFFER, m_readbackFbo);
            m_gl.FramebufferTexture2D(kGL_DRAW_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, e.srcTex, 0);
            m_gl.Disable(kGL_SCISSOR_TEST);
            m_gl.BlitFramebuffer(static_cast<GLint>(sx0 * m_scale), static_cast<GLint>(sy0 * m_scale),
                                 static_cast<GLint>((sx0 + cw) * m_scale), static_cast<GLint>((sy0 + ch) * m_scale),
                                 0, 0, static_cast<GLint>(tw), static_cast<GLint>(th),
                                 kGL_COLOR_BUFFER_BIT, kGL_NEAREST);
            return true;
        }

        GLuint resolveGpuL2lTexture(GpuL2lEntry &e, const uint32_t *palette, uint32_t palCount, uint64_t palHash)
        {
            if (e.resolvedTex && e.resolvedSeq == e.seq && e.resolvedPalHash == palHash)
                return e.resolvedTex;

            int mode = 3;
            if (palette && palCount > 0u)
            {
                std::array<uint32_t, 256> clutBuf{};
                const uint32_t n = std::min<uint32_t>(palCount, 256u);
                std::memcpy(clutBuf.data(), palette, n * sizeof(uint32_t));
                m_gl.BindTexture(kGL_TEXTURE_2D, m_clutTex);
                m_gl.PixelStorei(kGL_UNPACK_ALIGNMENT, 4);
                m_gl.TexSubImage2D(kGL_TEXTURE_2D, 0, 0, 0, 256, 1, kGL_RGBA, kGL_UNSIGNED_BYTE, clutBuf.data());
                if (e.spsm == GS_PSM_T8H)
                    mode = 0;
                else if (e.spsm == GS_PSM_T4HH)
                    mode = 1;
                else if (e.spsm == GS_PSM_T4HL)
                    mode = 2;
            }

            m_gl.BindFramebuffer(kGL_FRAMEBUFFER, m_workFbo);
            m_gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, e.resolvedTex, 0);
            m_gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_DEPTH_ATTACHMENT, kGL_TEXTURE_2D, 0, 0);
            m_gl.Viewport(0, 0, static_cast<GLsizei>(e.texW), static_cast<GLsizei>(e.texH));
            m_gl.Disable(kGL_SCISSOR_TEST);
            m_gl.Disable(kGL_DEPTH_TEST);
            m_gl.Disable(kGL_BLEND);
            m_gl.Disable(kGL_CULL_FACE);
            m_gl.DepthMask(kGL_FALSE);
            m_gl.ColorMask(kGL_TRUE, kGL_TRUE, kGL_TRUE, kGL_TRUE);

            m_gl.UseProgram(m_progClutL2l);
            m_gl.ActiveTexture(kGL_TEXTURE0);
            m_gl.BindTexture(kGL_TEXTURE_2D, e.srcTex);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MIN_FILTER, kGL_NEAREST);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MAG_FILTER, kGL_NEAREST);
            m_gl.ActiveTexture(kGL_TEXTURE1);
            m_gl.BindTexture(kGL_TEXTURE_2D, m_clutTex);
            m_gl.Uniform1i(m_uClutL2lTex, 0);
            m_gl.Uniform1i(m_uClutL2lClut, 1);
            m_gl.Uniform1i(m_uClutL2lMode, mode);

            const GpuVertex quad[6] = {
                {-1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1, 1, 1, 1, 1},
                { 1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1, 1, 1, 1, 1},
                { 1.0f,  1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1, 1, 1, 1, 1},
                {-1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1, 1, 1, 1, 1},
                { 1.0f,  1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1, 1, 1, 1, 1},
                {-1.0f,  1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1, 1, 1, 1},
            };
            m_gl.BindVertexArray(m_vao);
            m_gl.BindBuffer(kGL_ARRAY_BUFFER, m_vbo);
            m_gl.BufferSubData(kGL_ARRAY_BUFFER, 0, sizeof(quad), quad);
            m_gl.DrawArrays(kGL_TRIANGLES, 0, 6);

            e.resolvedSeq = e.seq;
            e.resolvedPalHash = palHash;
            return e.resolvedTex;
        }

        uint64_t computePageGenHash(uint32_t startPage, uint32_t endPage) const
        {
            uint64_t h = 14695981039346656037ull;
            for (uint32_t p = startPage; p <= endPage && p < 512u; ++p)
            {
                h ^= m_glPageGen[p];
                h *= 1099511628211ull;
            }
            return h;
        }

        GLuint resolveTexture(const BatchKey &bk, const uint32_t *palette, uint32_t palCount, const GSTexaReg &texa,
                              float &outUvScaleX, float &outUvScaleY, bool &outIsRt)
        {
            outUvScaleX = 1.0f;
            outUvScaleY = 1.0f;
            outIsRt = false;

            // Check if sampling a live GPU RenderTarget (e.g. fbp=482 text, bloom buffer, self-overlap)
            auto rtIt = m_renderTargets.find(bk.tbp0);
            if (rtIt != m_renderTargets.end())
            {
                RenderTarget &srcRt = rtIt->second;
                // Only use RT texture directly if it is newer than CPU VRAM uploads AND compatible format
                const bool fmtCompat = (bk.tpsm == GS_PSM_CT32 || bk.tpsm == GS_PSM_CT24 ||
                                        bk.tpsm == GS_PSM_CT16 || bk.tpsm == GS_PSM_CT16S);
                if (fmtCompat && !isVramNewerThanRt(srcRt) && srcRt.lastGpuWriteSeq > 0u)
                {
                    outUvScaleX = static_cast<float>(bk.texW) / static_cast<float>(srcRt.width);
                    outUvScaleY = static_cast<float>(bk.texH) / static_cast<float>(srcRt.height);
                    outIsRt = true;
                    if (bk.selfOverlap)
                    {
                        const uint32_t sw = srcRt.width * static_cast<uint32_t>(m_scale);
                        const uint32_t sh = srcRt.height * static_cast<uint32_t>(m_scale);
                        ensureScratchTexture(sw, sh);
                        m_gl.BindFramebuffer(kGL_READ_FRAMEBUFFER, m_workFbo);
                        m_gl.FramebufferTexture2D(kGL_READ_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, srcRt.colorTex, 0);
                        m_gl.BindFramebuffer(kGL_DRAW_FRAMEBUFFER, m_scratchFbo);
                        m_gl.FramebufferTexture2D(kGL_DRAW_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, m_scratchTex, 0);
                        m_gl.Disable(kGL_SCISSOR_TEST);
                        m_gl.BlitFramebuffer(0, 0, static_cast<GLint>(sw), static_cast<GLint>(sh),
                                             0, 0, static_cast<GLint>(sw), static_cast<GLint>(sh),
                                             kGL_COLOR_BUFFER_BIT, kGL_NEAREST);
                        return m_scratchTex;
                    }
                    return srcRt.colorTex;
                }
            }

            // Otherwise resolve from CPU-uploaded VRAM texture cache!
            uint32_t sp = 0u, ep = 0u;
            computePageBounds(bk.tbp0, std::max<uint32_t>(bk.tbw, 1u), bk.tpsm, bk.texH, sp, ep);

            // Check GPU-only L2L shadow/paletted/color texture cache (eliminates per-frame glReadPixels!)
            auto l2lIt = m_gpuL2l.find(bk.tbp0);
            if (l2lIt != m_gpuL2l.end())
            {
                GpuL2lEntry &e = l2lIt->second;
                const bool isColorL2l = (e.dpsm == GS_PSM_CT32 || e.dpsm == GS_PSM_CT24 ||
                                         e.dpsm == GS_PSM_CT16 || e.dpsm == GS_PSM_CT16S) &&
                                        (bk.tpsm == GS_PSM_CT32 || bk.tpsm == GS_PSM_CT24 ||
                                         bk.tpsm == GS_PSM_CT16 || bk.tpsm == GS_PSM_CT16S);
                if (e.srcTex && e.seq >= maxPageUploadSeq(sp, ep))
                {
                    if (isColorL2l && e.w > 0u && e.h > 0u && e.w <= bk.texW && e.h <= bk.texH)
                    {
                        outUvScaleX = static_cast<float>(bk.texW) / static_cast<float>(e.w);
                        outUvScaleY = static_cast<float>(bk.texH) / static_cast<float>(e.h);
                        outIsRt = true;
                        return e.srcTex;
                    }
                    if (e.w == bk.texW && e.h == bk.texH && e.dpsm == bk.tpsm)
                    {
                        return resolveGpuL2lTexture(e, palette, palCount, bk.palHash);
                    }
                }
            }

            TexCacheKey key{bk.tbp0, bk.texW, bk.texH, bk.tbw, bk.tpsm, bk.texaPacked, bk.palHash};
            const uint64_t genHash = computePageGenHash(sp, ep);

            auto it = m_texCache.find(key);
            if (it != m_texCache.end() && it->second.pageGenHash == genHash)
            {
                it->second.lastUsedSeq = ++m_seq;
                return it->second.texId;
            }

            // Fast content-hash cache for page-aligned streaming ring-buffer textures (PATH 3):
            // when the exact same texture bytes are uploaded to a different VRAM slot each frame,
            // reuse the existing GPU texture with zero CPU unswizzle and zero glTexSubImage2D!
            bool useHashCache = false;
            TexHashKey hashKey{};
            const UploadSlot *matchingSlot = nullptr;
            if ((bk.tbp0 & 31u) == 0u)
            {
                auto slotIt = m_uploadSlots.find(bk.tbp0);
                if (slotIt != m_uploadSlots.end())
                {
                    const UploadSlot &slot = slotIt->second;
                    if (slot.dsax == 0u && slot.dsay == 0u &&
                        slot.startPage <= sp && slot.endPage >= ep &&
                        slot.seq >= maxPageUploadSeq(sp, ep))
                    {
                        bool rtTouched = false;
                        for (const auto &rkv : m_renderTargets)
                        {
                            const RenderTarget &rt = rkv.second;
                            if (!(rt.endPage < sp || rt.startPage > ep) && rt.lastGpuWriteSeq > slot.seq)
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
                                return hit->second.texId;
                            }
                        }
                    }
                }
            }

            const uint32_t tw = bk.texW;
            const uint32_t th = bk.texH;
            const uint32_t tbw = std::max<uint32_t>(bk.tbw, 1u);
            const void *directUploadPtr = nullptr;
            if (matchingSlot && !matchingSlot->swizzled && !matchingSlot->linearBytes.empty() &&
                bk.tpsm == GS_PSM_CT32 && matchingSlot->dpsm == GS_PSM_CT32 &&
                matchingSlot->dbw == tbw && matchingSlot->rrw == tw && matchingSlot->rrh >= th &&
                matchingSlot->linearBytes.size() >= static_cast<size_t>(tw) * th * 4u)
            {
                directUploadPtr = matchingSlot->linearBytes.data();
            }

            if (!directUploadPtr)
            {
                materializeLinearUploads(sp, ep);
                m_decodeBuf.resize(static_cast<size_t>(tw) * th);
                const uint8_t *vram = m_glVram.data();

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
                            row[x] = applyTexaGl(texa, GS_PSM_CT16S, rgba5551To8888(GSMem::PixelStorageTraits<GSMem::C16S>::Read(m_tables.c16s, vram, bk.tbp0, tbw, x, y)));
                    }
                }
                else if (bk.tpsm == GS_PSM_CT16)
                {
                    for (uint32_t y = 0; y < th; ++y)
                    {
                        uint32_t *row = m_decodeBuf.data() + static_cast<size_t>(y) * tw;
                        for (uint32_t x = 0; x < tw; ++x)
                            row[x] = applyTexaGl(texa, GS_PSM_CT16, rgba5551To8888(GSMem::PixelStorageTraits<GSMem::C16>::Read(m_tables.c16, vram, bk.tbp0, tbw, x, y)));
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
                                row[x] = applyTexaGl(texa, bk.tpsm, raw);
                        }
                    }
                }
                directUploadPtr = m_decodeBuf.data();
            }

            if (useHashCache)
            {
                if (m_texByHash.size() >= 1024u)
                {
                    auto oldest = m_texByHash.begin();
                    for (auto cur = m_texByHash.begin(); cur != m_texByHash.end(); ++cur)
                        if (cur->second.lastUsedSeq < oldest->second.lastUsedSeq)
                            oldest = cur;
                    if (oldest->second.texId)
                        m_gl.DeleteTextures(1, &oldest->second.texId);
                    m_texByHash.erase(oldest);
                }
                const GLuint texId = createColorTexture(tw, th);
                m_gl.BindTexture(kGL_TEXTURE_2D, texId);
                m_gl.PixelStorei(kGL_UNPACK_ALIGNMENT, 4);
                m_gl.TexSubImage2D(kGL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(tw), static_cast<GLsizei>(th), kGL_RGBA, kGL_UNSIGNED_BYTE, directUploadPtr);
                m_gl.BindTexture(kGL_TEXTURE_2D, 0);
                m_texByHash.emplace(hashKey, TexHashEntry{texId, ++m_seq});
                return texId;
            }

            // Evict oldest if cache exceeds 1024 textures
            if (it == m_texCache.end() && m_texCache.size() >= 1024u)
            {
                auto oldest = m_texCache.begin();
                for (auto cur = m_texCache.begin(); cur != m_texCache.end(); ++cur)
                    if (cur->second.lastUsedSeq < oldest->second.lastUsedSeq)
                        oldest = cur;
                if (oldest->second.texId)
                    m_gl.DeleteTextures(1, &oldest->second.texId);
                m_texCache.erase(oldest);
            }

            GLuint texId = 0u;
            if (it != m_texCache.end())
            {
                texId = it->second.texId;
                it->second.pageGenHash = genHash;
                it->second.lastUsedSeq = ++m_seq;
                m_gl.BindTexture(kGL_TEXTURE_2D, texId);
                m_gl.PixelStorei(kGL_UNPACK_ALIGNMENT, 4);
                m_gl.TexSubImage2D(kGL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(tw), static_cast<GLsizei>(th), kGL_RGBA, kGL_UNSIGNED_BYTE, directUploadPtr);
            }
            else
            {
                texId = createColorTexture(tw, th);
                m_gl.BindTexture(kGL_TEXTURE_2D, texId);
                m_gl.PixelStorei(kGL_UNPACK_ALIGNMENT, 4);
                m_gl.TexSubImage2D(kGL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(tw), static_cast<GLsizei>(th), kGL_RGBA, kGL_UNSIGNED_BYTE, directUploadPtr);
                m_texCache.emplace(key, TexCacheEntry{texId, sp, ep, genHash, ++m_seq});
            }
            m_gl.BindTexture(kGL_TEXTURE_2D, 0);
            return texId;
        }

        void runCt16sGtoAShuffle(RenderTarget &rt)
        {
            const uint32_t sw = rt.width * static_cast<uint32_t>(m_scale);
            const uint32_t sh = rt.height * static_cast<uint32_t>(m_scale);
            ensureScratchTexture(sw, sh);
            m_gl.BindFramebuffer(kGL_READ_FRAMEBUFFER, m_workFbo);
            m_gl.FramebufferTexture2D(kGL_READ_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, rt.colorTex, 0);
            m_gl.BindFramebuffer(kGL_DRAW_FRAMEBUFFER, m_scratchFbo);
            m_gl.FramebufferTexture2D(kGL_DRAW_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, m_scratchTex, 0);
            m_gl.Disable(kGL_SCISSOR_TEST);
            m_gl.BlitFramebuffer(0, 0, static_cast<GLint>(sw), static_cast<GLint>(sh),
                                 0, 0, static_cast<GLint>(sw), static_cast<GLint>(sh),
                                 kGL_COLOR_BUFFER_BIT, kGL_NEAREST);

            m_gl.BindFramebuffer(kGL_FRAMEBUFFER, m_workFbo);
            m_gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, rt.colorTex, 0);
            m_gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_DEPTH_ATTACHMENT, kGL_TEXTURE_2D, 0, 0);
            m_gl.Viewport(0, 0, static_cast<GLsizei>(sw), static_cast<GLsizei>(sh));
            m_gl.Disable(kGL_SCISSOR_TEST);
            m_gl.Disable(kGL_DEPTH_TEST);
            m_gl.Disable(kGL_BLEND);
            m_gl.Disable(kGL_CULL_FACE);
            m_gl.DepthMask(kGL_FALSE);
            m_gl.ColorMask(kGL_FALSE, kGL_FALSE, kGL_FALSE, kGL_TRUE);

            m_gl.UseProgram(m_progGtoA);
            m_gl.ActiveTexture(kGL_TEXTURE0);
            m_gl.BindTexture(kGL_TEXTURE_2D, m_scratchTex);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MIN_FILTER, kGL_NEAREST);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MAG_FILTER, kGL_NEAREST);
            m_gl.Uniform1i(m_uGtoATex, 0);

            const GpuVertex quad[6] = {
                {-1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1, 1, 1, 1, 1},
                { 1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1, 1, 1, 1, 1},
                { 1.0f,  1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1, 1, 1, 1, 1},
                {-1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1, 1, 1, 1, 1},
                { 1.0f,  1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1, 1, 1, 1, 1},
                {-1.0f,  1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1, 1, 1, 1},
            };
            m_gl.BindVertexArray(m_vao);
            m_gl.BindBuffer(kGL_ARRAY_BUFFER, m_vbo);
            m_gl.BufferSubData(kGL_ARRAY_BUFFER, 0, sizeof(quad), quad);
            m_gl.DrawArrays(kGL_TRIANGLES, 0, 6);

            rt.lastGpuWriteSeq = ++m_seq;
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

        void flushDrawBatch(const BatchKey &bk, const std::vector<GpuVertex> &verts,
                            const uint32_t *palette, uint32_t palCount, const GSTexaReg &texa)
        {
            if (verts.empty())
                return;

            const uint32_t rtW = std::max<uint32_t>(64u, bk.fbw * 64u);
            const uint32_t rtH = computeRtHeight(rtW, bk.scY1, bk.fpsm);
            RenderTarget &rt = getOrCreateRenderTarget(bk.fbpBlock, rtW, rtH, bk.fpsm);
            if (isVramNewerThanRt(rt))
                uploadVramToRenderTarget(rt, rt.width, rt.height);
            rt.gToADoneThisPass = false;

            DepthTarget &dt = getOrCreateDepthTarget(bk.zbpBlock, rt.width, rt.height);

            // Resolve texture BEFORE binding draw FBO (since selfOverlap blits from rt!)
            GLuint texId = m_whiteTex;
            float uvScaleX = 1.0f, uvScaleY = 1.0f;
            bool isRtTex = false;
            if (bk.tme)
            {
                texId = resolveTexture(bk, palette, palCount, texa, uvScaleX, uvScaleY, isRtTex);
            }

            // Determine whether PS2 ALPHA_1 blend requires exact shader evaluation (e.g. Ad modes like 0x94, 0x58, or non-HW combos)
            const uint8_t alphaLow = static_cast<uint8_t>(bk.alpha & 0xFFu);
            const uint8_t alphaFix = static_cast<uint8_t>((bk.alpha >> 32) & 0xFFu);
            const float fixNorm = static_cast<float>(alphaFix) / 128.0f;
            const uint8_t asel = alphaLow & 3u;
            const uint8_t bsel = (alphaLow >> 2) & 3u;
            const uint8_t csel = (alphaLow >> 4) & 3u;
            const uint8_t dsel = (alphaLow >> 6) & 3u;
            const bool isExactHwBlend = !bk.abe || (asel == bsel) ||
                                        alphaLow == 0x44u || alphaLow == 0x48u || alphaLow == 0x42u ||
                                        alphaLow == 0x64u || alphaLow == 0x68u || alphaLow == 0x69u ||
                                        (asel == 0u && bsel == 2u && csel == 0u && dsel == 2u) ||
                                        (asel == 2u && bsel == 0u && csel == 2u && dsel == 1u);
            const bool needsShaderBlend = bk.abe && !isExactHwBlend;

            // PS2 Destination Alpha Test (DATE) or exact shader blend: snapshot destination RT into m_scratchTex!
            const bool dateEnabled = ((bk.test >> 14) & 1ull) != 0ull &&
                                     (bk.fpsm == GS_PSM_CT32 || bk.fpsm == GS_PSM_CT16 || bk.fpsm == GS_PSM_CT16S);
            const int datm = static_cast<int>((bk.test >> 15) & 1ull);
            const bool needDstSnapshot = dateEnabled || needsShaderBlend;
            const bool scratchAlreadyHasDst = isRtTex && bk.selfOverlap;
            if (needDstSnapshot && !scratchAlreadyHasDst)
            {
                const uint32_t sw = rt.width * static_cast<uint32_t>(m_scale);
                const uint32_t sh = rt.height * static_cast<uint32_t>(m_scale);
                ensureScratchTexture(sw, sh);
                m_gl.BindFramebuffer(kGL_READ_FRAMEBUFFER, m_workFbo);
                m_gl.FramebufferTexture2D(kGL_READ_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, rt.colorTex, 0);
                m_gl.BindFramebuffer(kGL_DRAW_FRAMEBUFFER, m_scratchFbo);
                m_gl.FramebufferTexture2D(kGL_DRAW_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, m_scratchTex, 0);
                m_gl.Disable(kGL_SCISSOR_TEST);
                m_gl.BlitFramebuffer(0, 0, static_cast<GLint>(sw), static_cast<GLint>(sh),
                                     0, 0, static_cast<GLint>(sw), static_cast<GLint>(sh),
                                     kGL_COLOR_BUFFER_BIT, kGL_NEAREST);
            }

            m_gl.BindFramebuffer(kGL_FRAMEBUFFER, m_workFbo);
            m_gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, rt.colorTex, 0);
            m_gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_DEPTH_ATTACHMENT, kGL_TEXTURE_2D, dt.depthTex, 0);

            const GLsizei vpW = static_cast<GLsizei>(rt.width * static_cast<uint32_t>(m_scale));
            const GLsizei vpH = static_cast<GLsizei>(rt.height * static_cast<uint32_t>(m_scale));
            m_gl.Viewport(0, 0, vpW, vpH);
            m_gl.Disable(kGL_CULL_FACE);
            m_gl.Disable(kGL_DITHER);

            // Scissor (no Y-flip needed because sy=0 maps to y_ndc=-1 = GL bottom!)
            const GLint scX = static_cast<GLint>(bk.scX0) * m_scale;
            const GLint scY = static_cast<GLint>(bk.scY0) * m_scale;
            const GLsizei scW = static_cast<GLsizei>(bk.scX1 >= bk.scX0 ? (bk.scX1 - bk.scX0 + 1u) : 0u) * m_scale;
            const GLsizei scH = static_cast<GLsizei>(bk.scY1 >= bk.scY0 ? (bk.scY1 - bk.scY0 + 1u) : 0u) * m_scale;
            m_gl.Enable(kGL_SCISSOR_TEST);
            m_gl.Scissor(scX, scY, scW, scH);

            // Depth test
            const uint32_t ztst = static_cast<uint32_t>((bk.test >> 17) & 3u);
            m_gl.Enable(kGL_DEPTH_TEST);
            switch (ztst)
            {
            case 0: m_gl.DepthFunc(kGL_NEVER); break;
            case 1: m_gl.DepthFunc(kGL_ALWAYS); break;
            case 2: m_gl.DepthFunc(kGL_GEQUAL); break;
            case 3: m_gl.DepthFunc(kGL_GREATER); break;
            }
            const bool writeDepth = (bk.zmask == 0u);
            m_gl.DepthMask(writeDepth ? kGL_TRUE : kGL_FALSE);

            // Color write mask from FBMSK
            const GLboolean rM = ((bk.fbmsk & 0x000000FFu) != 0x000000FFu) ? kGL_TRUE : kGL_FALSE;
            const GLboolean gM = ((bk.fbmsk & 0x0000FF00u) != 0x0000FF00u) ? kGL_TRUE : kGL_FALSE;
            const GLboolean bM = ((bk.fbmsk & 0x00FF0000u) != 0x00FF0000u) ? kGL_TRUE : kGL_FALSE;
            const GLboolean aM = (bk.fpsm != GS_PSM_CT24 && ((bk.fbmsk & 0xFF000000u) != 0xFF000000u)) ? kGL_TRUE : kGL_FALSE;
            m_gl.ColorMask(rM, gM, bM, aM);

            // PS2 Alpha Blending
            int shaderBlendMode = 0;

            if (needsShaderBlend)
            {
                shaderBlendMode = 4;
                m_gl.Disable(kGL_BLEND);
            }
            else if (bk.abe)
            {
                m_gl.Enable(kGL_BLEND);

                if (asel == bsel)
                {
                    // (X - X) * C + D = D (e.g. 0x0a: d=0 -> Cs, 0x4a: d=1 -> Cd, 0x8a: d=2 -> 0)
                    m_gl.BlendEquationSeparate(kGL_FUNC_ADD, kGL_FUNC_ADD);
                    if (dsel == 0u)
                        m_gl.BlendFuncSeparate(kGL_ONE, kGL_ZERO, kGL_ONE, kGL_ZERO);
                    else if (dsel == 1u)
                        m_gl.BlendFuncSeparate(kGL_ZERO, kGL_ONE, kGL_ONE, kGL_ZERO);
                    else
                        m_gl.BlendFuncSeparate(kGL_ZERO, kGL_ZERO, kGL_ONE, kGL_ZERO);
                }
                else if (alphaLow == 0x44u) // (Cs - Cd) * As + Cd
                {
                    m_gl.BlendEquationSeparate(kGL_FUNC_ADD, kGL_FUNC_ADD);
                    m_gl.BlendFuncSeparate(kGL_SRC1_ALPHA, kGL_ONE_MINUS_SRC1_ALPHA, kGL_ONE, kGL_ZERO);
                }
                else if (alphaLow == 0x48u) // Cs * As + Cd
                {
                    shaderBlendMode = 3; // handles As in [0..2] accurately!
                    m_gl.BlendEquationSeparate(kGL_FUNC_ADD, kGL_FUNC_ADD);
                    m_gl.BlendFuncSeparate(kGL_ONE, kGL_ONE, kGL_ONE, kGL_ZERO);
                }
                else if (alphaLow == 0x42u) // Cd - Cs * As
                {
                    m_gl.BlendEquationSeparate(kGL_FUNC_REVERSE_SUBTRACT, kGL_FUNC_ADD);
                    m_gl.BlendFuncSeparate(kGL_SRC1_ALPHA, kGL_ONE, kGL_ONE, kGL_ZERO);
                }
                else if (alphaLow == 0x64u) // (Cs - Cd) * FIX + Cd
                {
                    m_gl.BlendColor(0.0f, 0.0f, 0.0f, std::min(fixNorm, 1.0f));
                    m_gl.BlendEquationSeparate(kGL_FUNC_ADD, kGL_FUNC_ADD);
                    m_gl.BlendFuncSeparate(kGL_CONSTANT_ALPHA, kGL_ONE_MINUS_CONSTANT_ALPHA, kGL_ONE, kGL_ZERO);
                }
                else if (alphaLow == 0x68u) // Cs * FIX + Cd
                {
                    m_gl.BlendColor(0.0f, 0.0f, 0.0f, std::min(fixNorm, 1.0f));
                    m_gl.BlendEquationSeparate(kGL_FUNC_ADD, kGL_FUNC_ADD);
                    m_gl.BlendFuncSeparate(kGL_CONSTANT_ALPHA, kGL_ONE, kGL_ONE, kGL_ZERO);
                }
                else if (alphaLow == 0x69u) // Cd * (1 + FIX/128)
                {
                    shaderBlendMode = 2;
                    m_gl.BlendEquationSeparate(kGL_FUNC_ADD, kGL_FUNC_ADD);
                    m_gl.BlendFuncSeparate(kGL_DST_COLOR, kGL_ONE, kGL_ONE, kGL_ZERO);
                }
                else if (alphaLow == 0x89u) // Cd * As / 128 (shadow multiply!)
                {
                    shaderBlendMode = 1;
                    m_gl.BlendEquationSeparate(kGL_FUNC_ADD, kGL_FUNC_ADD);
                    m_gl.BlendFuncSeparate(kGL_DST_COLOR, kGL_ZERO, kGL_ONE, kGL_ZERO);
                }
                else if (asel == 0u && bsel == 2u && csel == 0u && dsel == 2u) // Cs * As
                {
                    m_gl.BlendEquationSeparate(kGL_FUNC_ADD, kGL_FUNC_ADD);
                    m_gl.BlendFuncSeparate(kGL_SRC1_ALPHA, kGL_ZERO, kGL_ONE, kGL_ZERO);
                }
                else if (asel == 2u && bsel == 0u && csel == 2u && dsel == 1u) // Cd - Cs * FIX
                {
                    m_gl.BlendColor(0.0f, 0.0f, 0.0f, std::min(fixNorm, 1.0f));
                    m_gl.BlendEquationSeparate(kGL_FUNC_REVERSE_SUBTRACT, kGL_FUNC_ADD);
                    m_gl.BlendFuncSeparate(kGL_CONSTANT_ALPHA, kGL_ONE, kGL_ONE, kGL_ZERO);
                }
            }
            else
            {
                m_gl.Disable(kGL_BLEND);
            }

            // Bind shader & uniforms
            m_gl.UseProgram(m_progMain);
            m_gl.ActiveTexture(kGL_TEXTURE0);
            m_gl.BindTexture(kGL_TEXTURE_2D, texId);
            const GLint filt = bk.linear ? kGL_LINEAR : kGL_NEAREST;
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MIN_FILTER, filt);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MAG_FILTER, filt);
            const uint32_t wrapU = static_cast<uint32_t>(bk.clamp & 3u);
            const uint32_t wrapV = static_cast<uint32_t>((bk.clamp >> 2) & 3u);
            const bool canHwRepeat = !isRtTex && (std::fabs(uvScaleX - 1.0f) < 1e-4f) && (std::fabs(uvScaleY - 1.0f) < 1e-4f);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_WRAP_S, (wrapU == 0u && canHwRepeat) ? kGL_REPEAT : kGL_CLAMP_TO_EDGE);
            m_gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_WRAP_T, (wrapV == 0u && canHwRepeat) ? kGL_REPEAT : kGL_CLAMP_TO_EDGE);

            m_gl.Uniform1i(m_uTex, 0);
            m_gl.ActiveTexture(kGL_TEXTURE1);
            m_gl.BindTexture(kGL_TEXTURE_2D, needDstSnapshot ? m_scratchTex : m_whiteTex);
            m_gl.ActiveTexture(kGL_TEXTURE0);
            m_gl.Uniform1i(m_uDstTex, 1);
            m_gl.Uniform1i(m_uDate, dateEnabled ? 1 : 0);
            m_gl.Uniform1i(m_uDatm, datm);
            m_gl.Uniform1i(m_uTme, bk.tme ? 1 : 0);
            m_gl.Uniform1i(m_uTfx, static_cast<GLint>(bk.tfx));
            m_gl.Uniform1i(m_uTcc, static_cast<GLint>(bk.tcc));
            m_gl.Uniform1i(m_uFge, bk.fge ? 1 : 0);
            m_gl.Uniform3f(m_uFogCol, bk.fogR / 255.0f, bk.fogG / 255.0f, bk.fogB / 255.0f);
            m_gl.Uniform1i(m_uFba, (bk.fba & 1ull) ? 1 : 0);
            // Render-target post-process passes should clamp rather than wrap across opposite screen edges
            // when FST=1 bilinear half-texel shifts push coordinates slightly past [0, texSize].
            m_gl.Uniform1i(m_uWrapU, static_cast<GLint>((isRtTex && wrapU == 0u) ? 1u : wrapU));
            m_gl.Uniform1i(m_uWrapV, static_cast<GLint>((isRtTex && wrapV == 0u) ? 1u : wrapV));
            m_gl.Uniform4f(m_uClampRegion,
                           static_cast<float>((bk.clamp >> 4) & 0x3FFu),
                           static_cast<float>((bk.clamp >> 14) & 0x3FFu),
                           static_cast<float>((bk.clamp >> 24) & 0x3FFu),
                           static_cast<float>((bk.clamp >> 34) & 0x3FFu));
            m_gl.Uniform2f(m_uTexSize, static_cast<float>(std::max<uint16_t>(bk.texW, 1u)), static_cast<float>(std::max<uint16_t>(bk.texH, 1u)));
            m_gl.Uniform2f(m_uUvScale, uvScaleX, uvScaleY);
            m_gl.Uniform1i(m_uBlendMode, shaderBlendMode);
            m_gl.Uniform1f(m_uFixAlpha, fixNorm);
            m_gl.Uniform1i(m_uPabe, bk.pabe ? 1 : 0);
            m_gl.Uniform4i(m_uAlphaAbcd, static_cast<GLint>(asel), static_cast<GLint>(bsel), static_cast<GLint>(csel), static_cast<GLint>(dsel));
            // Subtle positive Z bias for coplanar alpha-blended overlays/decals using GEQUAL depth test (e.g. Questionnaire text on 3D paper)
            const float zBias = (bk.abe && ztst == 2u) ? (isRtTex ? 8.0e-5f : 3.0e-5f) : 0.0f;
            m_gl.Uniform1f(m_uZBias, zBias);

            // Upload vertices
            if (verts.size() > m_vboCapacityVerts)
            {
                m_vboCapacityVerts = verts.size() * 2u;
                m_gl.BindBuffer(kGL_ARRAY_BUFFER, m_vbo);
                m_gl.BufferData(kGL_ARRAY_BUFFER, static_cast<GLsizeiptr>(m_vboCapacityVerts * sizeof(GpuVertex)), nullptr, kGL_STREAM_DRAW);
            }
            m_gl.BindVertexArray(m_vao);
            m_gl.BindBuffer(kGL_ARRAY_BUFFER, m_vbo);
            m_gl.BufferSubData(kGL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(verts.size() * sizeof(GpuVertex)), verts.data());

            const GLenum glPrim = (bk.primKind == 0u) ? kGL_TRIANGLES : (bk.primKind == 1u ? kGL_LINES : kGL_POINTS);
            if (const char *diagDir = std::getenv("PS2X_DIAG_DIR"); diagDir && diagDir[0] != '\0')
            {
                static uint64_t s_df = 0;
                static uint32_t s_db = 0, s_dfc = 0;
                if (m_lastVsyncTick != s_df) { s_df = m_lastVsyncTick; s_db = 0; ++s_dfc; }
                if (s_dfc == 12u && (bk.fbpBlock == 0u || bk.fbpBlock == 112u * 32u))
                {
                    bool interesting = (bk.primKind != 0u);
                    if (!interesting && verts.size() >= 6u)
                    {
                        const float y0 = (verts[0].y + 1.0f) * 0.5f * rtH;
                        const float y2 = (verts[2].y + 1.0f) * 0.5f * rtH;
                        const float x0 = (verts[0].x + 1.0f) * 0.5f * rtW;
                        const float x2 = (verts[2].x + 1.0f) * 0.5f * rtW;
                        if (std::fabs(y2 - y0) <= 4.0f && std::fabs(x2 - x0) >= 8.0f)
                            interesting = true;
                    }
                    if (interesting || s_db >= 180u)
                    {
                        const float x0 = (verts[0].x + 1.0f) * 0.5f * rtW;
                        const float y0 = (verts[0].y + 1.0f) * 0.5f * rtH;
                        const float x1 = verts.size() > 1 ? (verts[1].x + 1.0f) * 0.5f * rtW : x0;
                        const float y1 = verts.size() > 1 ? (verts[1].y + 1.0f) * 0.5f * rtH : y0;
                        std::printf("[ECHO_B] b#%u pk=%u fbp=%u tme=%u tbp=%u abe=%u a=0x%02x test=0x%llx zt=%u zm=%u date=%u datm=%d fbmsk=0x%08x vc=%zu v0=(%.1f,%.1f,z=%.5f,col=%.2f,%.2f,%.2f,%.2f) v1=(%.1f,%.1f,z=%.5f)\n",
                                    s_db, bk.primKind, bk.fbpBlock / 32u, bk.tme, bk.tbp0, bk.abe, alphaLow,
                                    static_cast<unsigned long long>(bk.test), ztst, bk.zmask, dateEnabled ? 1u : 0u, datm, bk.fbmsk, verts.size(),
                                    x0, y0, verts[0].z, verts[0].r, verts[0].g, verts[0].b, verts[0].a,
                                    x1, y1, verts.size() > 1 ? verts[1].z : verts[0].z);
                    }
                    ++s_db;
                }
            }

            // PS2 Alpha Test (including exact 2-pass AFAIL handling!)
            const bool ate = (bk.test & 1ull) != 0ull;
            const int atst = static_cast<int>((bk.test >> 1) & 7u);
            const float aref = static_cast<float>((bk.test >> 4) & 0xFFu);
            const int afail = static_cast<int>((bk.test >> 12) & 3u);

            if (!ate || atst == 1)
            {
                m_gl.Uniform1i(m_uAte, 0);
                m_gl.Uniform1i(m_uAteInvert, 0);
                m_gl.DrawArrays(glPrim, 0, static_cast<GLsizei>(verts.size()));
            }
            else if (afail == 0) // KEEP
            {
                m_gl.Uniform1i(m_uAte, 1);
                m_gl.Uniform1i(m_uAtst, atst);
                m_gl.Uniform1f(m_uAref, aref);
                m_gl.Uniform1i(m_uAteInvert, 0);
                m_gl.DrawArrays(glPrim, 0, static_cast<GLsizei>(verts.size()));
            }
            else if (afail == 1) // FB_ONLY
            {
                if (!writeDepth)
                {
                    // Alpha fail still writes FB; depth write is already off -> 1 pass with ATE off!
                    m_gl.Uniform1i(m_uAte, 0);
                    m_gl.Uniform1i(m_uAteInvert, 0);
                    m_gl.DrawArrays(glPrim, 0, static_cast<GLsizei>(verts.size()));
                }
                else
                {
                    m_gl.Uniform1i(m_uAte, 1);
                    m_gl.Uniform1i(m_uAtst, atst);
                    m_gl.Uniform1f(m_uAref, aref);
                    m_gl.Uniform1i(m_uAteInvert, 0);
                    m_gl.DrawArrays(glPrim, 0, static_cast<GLsizei>(verts.size()));
                    m_gl.DepthMask(kGL_FALSE);
                    m_gl.Uniform1i(m_uAteInvert, 1);
                    m_gl.DrawArrays(glPrim, 0, static_cast<GLsizei>(verts.size()));
                }
            }
            else if (afail == 2) // ZB_ONLY
            {
                m_gl.Uniform1i(m_uAte, 1);
                m_gl.Uniform1i(m_uAtst, atst);
                m_gl.Uniform1f(m_uAref, aref);
                m_gl.Uniform1i(m_uAteInvert, 0);
                m_gl.DrawArrays(glPrim, 0, static_cast<GLsizei>(verts.size()));
                if (writeDepth)
                {
                    m_gl.ColorMask(kGL_FALSE, kGL_FALSE, kGL_FALSE, kGL_FALSE);
                    m_gl.Uniform1i(m_uAteInvert, 1);
                    m_gl.DrawArrays(glPrim, 0, static_cast<GLsizei>(verts.size()));
                }
            }
            else // RGB_ONLY
            {
                m_gl.Uniform1i(m_uAte, 1);
                m_gl.Uniform1i(m_uAtst, atst);
                m_gl.Uniform1f(m_uAref, aref);
                m_gl.Uniform1i(m_uAteInvert, 0);
                m_gl.DrawArrays(glPrim, 0, static_cast<GLsizei>(verts.size()));
                m_gl.DepthMask(kGL_FALSE);
                m_gl.ColorMask(rM, gM, bM, kGL_FALSE);
                m_gl.Uniform1i(m_uAteInvert, 1);
                m_gl.DrawArrays(glPrim, 0, static_cast<GLsizei>(verts.size()));
            }

            float batchMaxNdcY = -1.0f;
            for (const auto &v : verts)
                if (v.y > batchMaxNdcY) batchMaxNdcY = v.y;
            const uint32_t vtxMaxY = static_cast<uint32_t>(std::ceil(std::clamp((batchMaxNdcY * 0.5f + 0.5f) * static_cast<float>(rt.height), 0.0f, static_cast<float>(rt.height))));
            const uint32_t scMaxY = std::min<uint32_t>(rt.height, static_cast<uint32_t>(bk.scY1) + 1u);
            const uint32_t writtenY = std::min<uint32_t>(vtxMaxY, scMaxY);
            if (writtenY > rt.maxWrittenY)
                rt.maxWrittenY = writtenY;

            rt.lastGpuWriteSeq = ++m_seq;
        }

        void executeCommandsOnGl(const std::vector<Cmd> &cmds, const std::vector<uint8_t> &uploadArena, const std::vector<uint32_t> &palArena)
        {
            BatchKey curKey{};
            bool hasBatch = false;
            std::vector<GpuVertex> batchVerts;
            batchVerts.reserve(4096);
            const uint32_t *batchPal = nullptr;
            uint32_t batchPalCount = 0u;
            GSTexaReg batchTexa{};

            auto flushBatch = [&]() {
                if (hasBatch && !batchVerts.empty())
                {
                    flushDrawBatch(curKey, batchVerts, batchPal, batchPalCount, batchTexa);
                    batchVerts.clear();
                }
                hasBatch = false;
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
                    std::fill(m_glVram.begin(), m_glVram.end(), 0u);
                    m_uploadSlots.clear();
                    for (auto &p : m_glPageGen) ++p;
                    m_glPageUploadSeq.fill(0u);
                    m_glDirectUploadSeq.fill(0u);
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
                    computePageBounds(dbp, effDbw, dpsm, dsay + rrh, sp, ep);
                    const uint64_t contentHash = hashBytes64(srcData, cmd.uploadSize);

                    // Fast dedup: if exact same bytes are already live at this VRAM address and untouched since, skip!
                    auto prevIt = m_uploadSlots.find(dbp);
                    if (prevIt != m_uploadSlots.end())
                    {
                        const UploadSlot &prev = prevIt->second;
                        if (prev.dbw == dbw && prev.dpsm == dpsm && prev.dsax == dsax && prev.dsay == dsay &&
                            prev.rrw == rrw && prev.rrh == rrh && prev.contentHash == contentHash &&
                            prev.seq >= maxPageUploadSeq(sp, ep))
                        {
                            bool rtTouched = false;
                            for (const auto &rkv : m_renderTargets)
                            {
                                const RenderTarget &rt = rkv.second;
                                if (!(rt.endPage < sp || rt.startPage > ep) && rt.lastGpuWriteSeq > prev.seq)
                                {
                                    rtTouched = true;
                                    break;
                                }
                            }
                            if (!rtTouched)
                                continue;
                        }
                    }

                    // Materialize any OTHER pending linear upload overlapping [sp..ep] before overwriting!
                    for (auto itSlot = m_uploadSlots.begin(); itSlot != m_uploadSlots.end(); )
                    {
                        if (itSlot->first != dbp && !(itSlot->second.endPage < sp || itSlot->second.startPage > ep))
                        {
                            if (!itSlot->second.swizzled && !itSlot->second.linearBytes.empty())
                                materializeLinearUploads(itSlot->second.startPage, itSlot->second.endPage);
                            itSlot = m_uploadSlots.erase(itSlot);
                        }
                        else
                        {
                            ++itSlot;
                        }
                    }

                    // Only defer linear storage for full-screen CT32 FMV frames (zero swizzle/unswizzle for FMVs!).
                    // All 3D textures swizzle straight into m_glVram so VRAM aliasing (CT32->T4/T8) is 100% bit-exact!
                    const bool canDeferLinear = (dsax == 0u && dsay == 0u && dpsm == GS_PSM_CT32 &&
                                                 rrw >= 512u && rrh >= 224u);
                    if (prevIt != m_uploadSlots.end() && !prevIt->second.swizzled && !prevIt->second.linearBytes.empty() &&
                        !(canDeferLinear && prevIt->second.rrw <= rrw && prevIt->second.rrh <= rrh && prevIt->second.dbw == dbw))
                    {
                        materializeLinearUploads(prevIt->second.startPage, prevIt->second.endPage);
                    }
                    const uint64_t seq = ++m_seq;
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
                        applyUploadChunkOnBuffer(m_glVram.data(), cmd.transfer, st, srcData, cmd.uploadSize);
                    }

                    if (sp < 512u)
                        m_glDirectUploadSeq[sp] = seq;
                    for (uint32_t p = sp; p <= ep && p < 512u; ++p)
                    {
                        ++m_glPageGen[p];
                        m_glPageUploadSeq[p] = seq;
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
                    // Check if source is a live GPU RT (e.g. shadow map T8H->T8 or T4HH->T4 extraction!)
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
                        }
                        else
                        {
                            readbackRtRegionToGlVram(rtIt->second, cmd.transfer);
                        }
                    }
                    else
                    {
                        applyLocalToLocalOnBuffer(m_glVram.data(), cmd.transfer);
                    }
                    if (!usedGpuL2l)
                        materializeLinearUploads(sp, ep);
                    for (uint32_t p = sp; p <= ep && p < 512u; ++p)
                    {
                        ++m_glPageGen[p];
                        m_glPageUploadSeq[p] = seq;
                    }
                    continue;
                }

                if (cmd.type == CmdType::WritePixelVram)
                {
                    flushBatch();
                    const uint32_t p = (cmd.transfer.bitbltbuf.dbp / 32u) & 511u;
                    materializeLinearUploads(p, p);
                    writeVramSwizzled(m_tables, m_glVram.data(), cmd.transfer.bitbltbuf.dpsm, cmd.transfer.bitbltbuf.dbp,
                                      std::max<uint32_t>(cmd.transfer.bitbltbuf.dbw, 1u),
                                      cmd.transfer.trxpos.dsax, cmd.transfer.trxpos.dsay, cmd.clearRgba);
                    ++m_glPageGen[p];
                    m_glPageUploadSeq[p] = ++m_seq;
                    continue;
                }

                if (cmd.type == CmdType::Clear)
                {
                    flushBatch();
                    const auto &ctx = cmd.batch.state.context;
                    const uint32_t fbpBlock = ctx.frame.fbp * 32u;
                    const uint32_t rtW = std::max<uint32_t>(64u, std::max<uint32_t>(ctx.frame.fbw, 1u) * 64u);
                    const uint32_t rtH = computeRtHeight(rtW, ctx.scissor.y1, ctx.frame.psm);
                    RenderTarget &rt = getOrCreateRenderTarget(fbpBlock, rtW, rtH, ctx.frame.psm);
                    m_gl.BindFramebuffer(kGL_FRAMEBUFFER, m_workFbo);
                    m_gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, rt.colorTex, 0);
                    m_gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_DEPTH_ATTACHMENT, kGL_TEXTURE_2D, 0, 0);
                    m_gl.Enable(kGL_SCISSOR_TEST);
                    m_gl.Scissor(static_cast<GLint>(ctx.scissor.x0) * m_scale,
                                 static_cast<GLint>(ctx.scissor.y0) * m_scale,
                                 static_cast<GLsizei>(ctx.scissor.x1 >= ctx.scissor.x0 ? (ctx.scissor.x1 - ctx.scissor.x0 + 1u) : 0u) * m_scale,
                                 static_cast<GLsizei>(ctx.scissor.y1 >= ctx.scissor.y0 ? (ctx.scissor.y1 - ctx.scissor.y0 + 1u) : 0u) * m_scale);
                    const uint32_t c = cmd.clearRgba;
                    m_gl.ColorMask(kGL_TRUE, kGL_TRUE, kGL_TRUE, kGL_TRUE);
                    m_gl.ClearColor((c & 0xFFu) / 255.0f, ((c >> 8) & 0xFFu) / 255.0f, ((c >> 16) & 0xFFu) / 255.0f, ((c >> 24) & 0xFFu) / 255.0f);
                    m_gl.Clear(kGL_COLOR_BUFFER_BIT);
                    const uint32_t clearMaxY = std::min<uint32_t>(rt.height, static_cast<uint32_t>(ctx.scissor.y1) + 1u);
                    if (clearMaxY > rt.maxWrittenY)
                        rt.maxWrittenY = clearMaxY;
                    rt.lastGpuWriteSeq = ++m_seq;
                    continue;
                }

                // CmdType::Draw
                const GSPrimitiveBatch &b = cmd.batch;
                const GSDrawState &st = b.state;
                const GSContext &ctx = st.context;
                const uint32_t fbpBlock = ctx.frame.fbp * 32u;
                const uint32_t fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);

                // Detect SHSM CT16S G->A lighting channel shuffle pass on a CT32 render target!
                if (st.prim.type == GS_PRIM_SPRITE && st.prim.tme &&
                    ctx.frame.psm == GS_PSM_CT16S && ctx.tex0.psm == GS_PSM_CT16S &&
                    ctx.tex0.tbp0 == fbpBlock && ((ctx.frame.fbmsk & 0xFFFFu) == 0x3FFFu))
                {
                    auto rtIt = m_renderTargets.find(fbpBlock);
                    if (rtIt != m_renderTargets.end() && rtIt->second.psm == GS_PSM_CT32)
                    {
                        flushBatch();
                        if (!rtIt->second.gToADoneThisPass)
                        {
                            runCt16sGtoAShuffle(rtIt->second);
                        }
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

                const float oxCheck = static_cast<float>(ctx.xyoffset.ofx) * (1.0f / 16.0f);
                const float oyCheck = static_cast<float>(ctx.xyoffset.ofy) * (1.0f / 16.0f);
                const float spriteMinX = std::min(b.vertices[0].x, b.vertices[1].x) - oxCheck;
                const float spriteMaxX = std::max(b.vertices[0].x, b.vertices[1].x) - oxCheck;
                const float spriteMinY = std::min(b.vertices[0].y, b.vertices[1].y) - oyCheck;
                const float spriteMaxY = std::max(b.vertices[0].y, b.vertices[1].y) - oyCheck;
                bool selfPassRestart = false;
                if (hasBatch && bk.selfOverlap)
                {
                    if (spriteMinX < selfOverlapMaxX - 0.5f)
                        selfPassRestart = true;
                    else if (st.prim.fst && selfWrMaxX > selfWrMinX)
                    {
                        const float srcMinU = std::min(b.vertices[0].u, b.vertices[1].u) * (1.0f / 16.0f);
                        const float srcMaxU = std::max(b.vertices[0].u, b.vertices[1].u) * (1.0f / 16.0f);
                        const float srcMinV = std::min(b.vertices[0].v, b.vertices[1].v) * (1.0f / 16.0f);
                        const float srcMaxV = std::max(b.vertices[0].v, b.vertices[1].v) * (1.0f / 16.0f);
                        // Strict interior overlap check: adjacent non-overlapping 32px strips ([0,32] then [32,64])
                        // do not read previously written texels and coalesce into a single snapshot+draw.
                        const bool uvHitsWritten = (srcMaxU > selfWrMinX + 0.01f) && (srcMinU < selfWrMaxX - 0.01f) &&
                                                   (srcMaxV > selfWrMinY + 0.01f) && (srcMinV < selfWrMaxY - 0.01f);
                        if (uvHitsWritten)
                            selfPassRestart = true;
                    }
                }

                if (hasBatch && (!(bk == curKey) || selfPassRestart || batchVerts.size() >= 60000u))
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
                auto rtExist = m_renderTargets.find(fbpBlock);
                const uint32_t effRtW = rtW;
                const uint32_t effRtH = (rtExist != m_renderTargets.end() && rtExist->second.fbw == fbw) ? std::max(rtH, rtExist->second.height) : rtH;
                const float invW2 = 2.0f / static_cast<float>(effRtW);
                const float invH2 = 2.0f / static_cast<float>(effRtH);
                const float ofx = static_cast<float>(ctx.xyoffset.ofx) * (1.0f / 16.0f);
                const float ofy = static_cast<float>(ctx.xyoffset.ofy) * (1.0f / 16.0f);
                const float invTexW = 1.0f / static_cast<float>(std::max<uint16_t>(st.textureWidth, 1u));
                const float invTexH = 1.0f / static_cast<float>(std::max<uint16_t>(st.textureHeight, 1u));
                const float zs = zScaleFor(ctx.zbuf.psm);

                auto makeVert = [&](const GSVertex &v, const GSVertex &colSrc) -> GpuVertex {
                    GpuVertex gv{};
                    gv.x = (v.x - ofx) * invW2 - 1.0f;
                    gv.y = (v.y - ofy) * invH2 - 1.0f;
                    const float zn = std::clamp(static_cast<float>(v.z) * zs, 0.0f, 1.0f);
                    gv.z = zn * 2.0f - 1.0f;
                    if (st.prim.fst)
                    {
                        gv.s = (static_cast<float>(v.u) * (1.0f / 16.0f)) * invTexW;
                        gv.t = (static_cast<float>(v.v) * (1.0f / 16.0f)) * invTexH;
                        gv.q = 1.0f;
                    }
                    else
                    {
                        gv.s = v.s;
                        gv.t = v.t;
                        gv.q = v.q;
                    }
                    gv.r = colSrc.r / 255.0f;
                    gv.g = colSrc.g / 255.0f;
                    gv.b = colSrc.b / 255.0f;
                    gv.a = colSrc.a / 255.0f;
                    gv.fog = v.fog / 255.0f;
                    return gv;
                };

                if (st.prim.type == GS_PRIM_SPRITE && b.vertexCount >= 2u)
                {
                    const GSVertex &v0 = b.vertices[0];
                    const GSVertex &v1 = b.vertices[1];
                    GpuVertex tl = makeVert(v0, v1);
                    GpuVertex br = makeVert(v1, v1);
                    // PS2 FST=1 bilinear sprites evaluate u(x0) at integer pixel x0 whereas OpenGL evaluates at x0+0.5!
                    // Shift UVs by -0.5 * (du/dx) when linear filtering is active so multi-pass bloom never drifts!
                    if (st.prim.tme && st.prim.fst && st.linearFilter)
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
                    batchVerts.push_back(tl);
                    batchVerts.push_back(tr);
                    batchVerts.push_back(br);
                    batchVerts.push_back(tl);
                    batchVerts.push_back(br);
                    batchVerts.push_back(bl);
                }
                else if ((st.prim.type == GS_PRIM_TRIANGLE || st.prim.type == GS_PRIM_TRISTRIP || st.prim.type == GS_PRIM_TRIFAN) && b.vertexCount >= 3u)
                {
                    const GSVertex &v0 = b.vertices[0];
                    const GSVertex &v1 = b.vertices[1];
                    const GSVertex &v2 = b.vertices[2];
                    batchVerts.push_back(makeVert(v0, st.prim.iip ? v0 : v2));
                    batchVerts.push_back(makeVert(v1, st.prim.iip ? v1 : v2));
                    batchVerts.push_back(makeVert(v2, v2));
                }
                else if ((st.prim.type == GS_PRIM_LINE || st.prim.type == GS_PRIM_LINESTRIP) && b.vertexCount >= 2u)
                {
                    const GSVertex &v0 = b.vertices[0];
                    const GSVertex &v1 = b.vertices[1];
                    batchVerts.push_back(makeVert(v0, st.prim.iip ? v0 : v1));
                    batchVerts.push_back(makeVert(v1, v1));
                }
                else if (st.prim.type == GS_PRIM_POINT && b.vertexCount >= 1u)
                {
                    batchVerts.push_back(makeVert(b.vertices[0], b.vertices[0]));
                }
            }

            flushBatch();
        }

        void restoreRaylibGlState()
        {
            m_gl.BindFramebuffer(kGL_FRAMEBUFFER, 0);
            if (m_hostVpW > 0 && m_hostVpH > 0)
                m_gl.Viewport(0, 0, static_cast<GLsizei>(m_hostVpW), static_cast<GLsizei>(m_hostVpH));
            m_gl.BindVertexArray(0);
            m_gl.BindBuffer(kGL_ARRAY_BUFFER, 0);
            m_gl.UseProgram(0);
            m_gl.ActiveTexture(kGL_TEXTURE0);
            m_gl.BindTexture(kGL_TEXTURE_2D, 0);
            m_gl.Disable(kGL_SCISSOR_TEST);
            m_gl.Disable(kGL_DEPTH_TEST);
            m_gl.Enable(kGL_BLEND);
            m_gl.BlendEquation(kGL_FUNC_ADD);
            m_gl.BlendFunc(kGL_SRC_ALPHA, kGL_ONE_MINUS_SRC_ALPHA);
            m_gl.ColorMask(kGL_TRUE, kGL_TRUE, kGL_TRUE, kGL_TRUE);
            m_gl.DepthMask(kGL_TRUE);
            m_gl.DepthFunc(kGL_LEQUAL);
        }

        GlApi m_gl{};
        VramSwizzleTables m_tables{};
        bool m_glReady = false;
        int m_scale = 3;
        int m_hostVpW = 1280;
        int m_hostVpH = 720;

        // Shared with gameThread under m_queueMutex
        mutable std::mutex m_queueMutex;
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
        GSPresentationRequest m_lastPresentRequest{};
        GlPresentResult m_lastPresentResult{};
        uint64_t m_lastVsyncTick = 0u;

        std::deque<CompletedFrame> m_completedFrames;
        std::vector<CompletedFrame> m_freeFrames;
        // Producer-private staging (gameThread only; atomically moved on DISPFB flip!)
        std::vector<Cmd> m_prodCmds;
        std::vector<uint8_t> m_prodUploadArena;
        std::vector<uint32_t> m_prodPalArena;
        bool m_seenDisplayFlip = false;
        // Main GL thread latched display registers (atomic with completed frames)
        bool m_hasLatchedFlipRegs = false;
        uint64_t m_latchedPmode = 0u;
        uint64_t m_latchedDispfb1 = 0u;
        uint64_t m_latchedDisplay1 = 0u;
        uint64_t m_latchedDispfb2 = 0u;
        uint64_t m_latchedDisplay2 = 0u;

        // Main GL thread only
        std::vector<uint8_t> m_glVram;
        std::array<uint64_t, 512> m_glPageGen{};
        std::array<uint64_t, 512> m_glPageUploadSeq{};
        std::array<uint64_t, 512> m_glDirectUploadSeq{};
        uint64_t m_seq = 1u;
        std::unordered_map<uint32_t, RenderTarget> m_renderTargets;
        std::unordered_map<uint64_t, DepthTarget> m_depthTargets;
        std::unordered_map<TexCacheKey, TexCacheEntry, TexCacheKeyHash> m_texCache;
        std::unordered_map<TexHashKey, TexHashEntry, TexHashKeyHash> m_texByHash;
        std::unordered_map<uint32_t, GpuL2lEntry> m_gpuL2l;
        std::unordered_map<uint32_t, UploadSlot> m_uploadSlots;
        std::vector<uint32_t> m_decodeBuf;

        GLuint m_progMain = 0, m_progGtoA = 0, m_progClutL2l = 0;
        GLuint m_vao = 0, m_vbo = 0;
        size_t m_vboCapacityVerts = 0;
        GLuint m_workFbo = 0, m_scratchFbo = 0, m_readbackFbo = 0;
        GLuint m_scratchTex = 0, m_stagingTex = 0, m_readbackTex = 0, m_whiteTex = 0, m_clutTex = 0;
        uint32_t m_scratchW = 0, m_scratchH = 0;
        uint32_t m_stagingW = 0, m_stagingH = 0;
        uint32_t m_readbackW = 0, m_readbackH = 0;

        GLint m_uTex = -1, m_uDstTex = -1, m_uDate = -1, m_uDatm = -1, m_uTme = -1, m_uTfx = -1, m_uTcc = -1, m_uFge = -1, m_uFogCol = -1;
        GLint m_uAte = -1, m_uAtst = -1, m_uAref = -1, m_uAteInvert = -1, m_uFba = -1;
        GLint m_uWrapU = -1, m_uWrapV = -1, m_uClampRegion = -1, m_uTexSize = -1, m_uUvScale = -1;
        GLint m_uBlendMode = -1, m_uFixAlpha = -1, m_uPabe = -1, m_uAlphaAbcd = -1, m_uZBias = -1, m_uGtoATex = -1;
        GLint m_uClutL2lTex = -1, m_uClutL2lClut = -1, m_uClutL2lMode = -1;
    };
} // namespace ps2_gl

#endif // defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
