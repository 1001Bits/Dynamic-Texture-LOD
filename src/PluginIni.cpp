#include "PluginIni.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace PluginIni
{
    namespace
    {
        std::wstring Utf8ToWide(const char* a_text)
        {
            if (!a_text || !*a_text) return {};
            const int needed = ::MultiByteToWideChar(CP_UTF8, 0, a_text, -1, nullptr, 0);
            if (needed <= 1) return {};
            std::wstring out(static_cast<std::size_t>(needed - 1), L'\0');
            ::MultiByteToWideChar(CP_UTF8, 0, a_text, -1, out.data(), needed);
            return out;
        }

        std::string WideToUtf8(const wchar_t* a_text, DWORD a_length)
        {
            if (!a_text || a_length == 0) return {};
            const int needed = ::WideCharToMultiByte(CP_UTF8, 0, a_text, static_cast<int>(a_length), nullptr, 0,
                nullptr, nullptr);
            if (needed <= 0) return {};
            std::string out(static_cast<std::size_t>(needed), '\0');
            ::WideCharToMultiByte(CP_UTF8, 0, a_text, static_cast<int>(a_length), out.data(), needed, nullptr, nullptr);
            return out;
        }
    }

    // The core reads the same file. A relative path would make Windows look in its own directory.
    const std::wstring& Path()
    {
        static const auto path = [] {
            std::error_code ec;
            return std::filesystem::absolute(L"Data/F4SE/Plugins/DynamicTextureLOD.ini", ec).wstring();
        }();
        return path;
    }

    std::uint32_t Read(const char* a_section, const char* a_key, std::uint32_t a_fallback)
    {
        const auto& path = Path();
        if (path.empty()) return a_fallback;
        const auto section = Utf8ToWide(a_section);
        const auto key = Utf8ToWide(a_key);
        return ::GetPrivateProfileIntW(section.c_str(), key.c_str(), static_cast<INT>(a_fallback), path.c_str());
    }

    std::string ReadString(const char* a_section, const char* a_key, const char* a_fallback)
    {
        const auto& path = Path();
        if (path.empty()) return a_fallback ? std::string(a_fallback) : std::string{};
        const auto section = Utf8ToWide(a_section);
        const auto key = Utf8ToWide(a_key);
        const auto fallback = Utf8ToWide(a_fallback);
        std::array<wchar_t, 2048> value{};
        const auto length = ::GetPrivateProfileStringW(section.c_str(), key.c_str(), fallback.c_str(), value.data(),
            static_cast<DWORD>(value.size()), path.c_str());
        return WideToUtf8(value.data(), length);
    }
}
