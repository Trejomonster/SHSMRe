#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace jsonu
{
    inline std::string escape(std::string_view s)
    {
        std::string out;
        out.reserve(s.size() + 16u);
        for (unsigned char c : s)
        {
            switch (c)
            {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u)
                {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                }
                else
                {
                    out.push_back(static_cast<char>(c));
                }
                break;
            }
        }
        return out;
    }

    inline std::string quote(std::string_view s)
    {
        return "\"" + escape(s) + "\"";
    }

    inline std::string extractString(std::string_view json, std::string_view key, std::string_view fallback = "")
    {
        const std::string needle = "\"" + std::string(key) + "\"";
        size_t pos = json.find(needle);
        if (pos == std::string_view::npos)
            return std::string(fallback);
        pos = json.find(':', pos + needle.size());
        if (pos == std::string_view::npos)
            return std::string(fallback);
        ++pos;
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n'))
            ++pos;
        if (pos >= json.size() || json[pos] != '"')
            return std::string(fallback);
        ++pos;
        std::string out;
        while (pos < json.size())
        {
            char c = json[pos++];
            if (c == '"')
                break;
            if (c == '\\' && pos < json.size())
            {
                char esc = json[pos++];
                switch (esc)
                {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                default:   out.push_back(esc); break;
                }
            }
            else
            {
                out.push_back(c);
            }
        }
        return out;
    }

    inline bool extractBool(std::string_view json, std::string_view key, bool fallback = false)
    {
        const std::string needle = "\"" + std::string(key) + "\"";
        size_t pos = json.find(needle);
        if (pos == std::string_view::npos)
            return fallback;
        pos = json.find(':', pos + needle.size());
        if (pos == std::string_view::npos)
            return fallback;
        ++pos;
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n'))
            ++pos;
        if (json.substr(pos, 4) == "true") return true;
        if (json.substr(pos, 5) == "false") return false;
        if (pos < json.size() && json[pos] == '1') return true;
        if (pos < json.size() && json[pos] == '0') return false;
        return fallback;
    }

    inline double extractNumber(std::string_view json, std::string_view key, double fallback = 0.0)
    {
        const std::string needle = "\"" + std::string(key) + "\"";
        size_t pos = json.find(needle);
        if (pos == std::string_view::npos)
            return fallback;
        pos = json.find(':', pos + needle.size());
        if (pos == std::string_view::npos)
            return fallback;
        ++pos;
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n'))
            ++pos;
        if (pos >= json.size())
            return fallback;
        char *endPtr = nullptr;
        std::string tmp(json.substr(pos, 64));
        const double val = std::strtod(tmp.c_str(), &endPtr);
        if (endPtr == tmp.c_str())
            return fallback;
        return val;
    }

    inline int extractInt(std::string_view json, std::string_view key, int fallback = 0)
    {
        return static_cast<int>(extractNumber(json, key, static_cast<double>(fallback)));
    }
}
