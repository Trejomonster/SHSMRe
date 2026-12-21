#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <filesystem>
#include <string>
#include <string_view>

namespace pathu
{
    inline std::wstring utf8ToWide(std::string_view s)
    {
        if (s.empty())
            return L"";
        const int sz = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        if (sz <= 0)
            return L"";
        std::wstring out(static_cast<size_t>(sz), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), sz);
        return out;
    }

    inline std::string wideToUtf8(std::wstring_view w)
    {
        if (w.empty())
            return "";
        const int sz = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        if (sz <= 0)
            return "";
        std::string out(static_cast<size_t>(sz), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), sz, nullptr, nullptr);
        return out;
    }

    inline std::filesystem::path fromUtf8(std::string_view utf8)
    {
        return std::filesystem::path(utf8ToWide(utf8));
    }

    inline std::string toUtf8(const std::filesystem::path &p)
    {
        return wideToUtf8(p.wstring());
    }
}
