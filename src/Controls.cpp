#include "Controls.h"
#include "FramePump.h"
#include "Lod.h"
#include "core/BudgetMode.h"
#include "core/Settings.h"

#include <cctype>
#include <charconv>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace
{
    std::atomic<bool> g_overlay{ false }, g_devKeys{ false };
    bool g_f11Down = false;  // render thread only

    std::wstring Absolute(const wchar_t* a_relative)
    {
        // A relative path would make Windows look in its own directory.
        std::error_code ec;
        return std::filesystem::absolute(a_relative, ec).wstring();
    }

    // MCM's saved settings, the plugin INI, MCM's defaults: the order Read asks them in.
    const std::array<std::wstring, 3>& Files()
    {
        static const std::array<std::wstring, 3> files{ Absolute(L"Data/MCM/Settings/DynamicTextureLOD.ini"),
            Absolute(L"Data/F4SE/Plugins/DynamicTextureLOD.ini"),
            Absolute(L"Data/MCM/Config/DynamicTextureLOD/settings.ini") };
        return files;
    }

    std::optional<std::string> ReadRaw(const wchar_t* a_section, const wchar_t* a_key, const std::wstring& a_file)
    {
        if (a_file.empty()) return std::nullopt;
        wchar_t buffer[128]{};
        static constexpr wchar_t kMissing[] = L"\x01";
        const auto length = ::GetPrivateProfileStringW(a_section, a_key, kMissing, buffer,
            static_cast<DWORD>(std::size(buffer)), a_file.c_str());
        std::wstring_view wsv(buffer, length);
        if (wsv == kMissing) return std::nullopt;
        while (!wsv.empty() && wsv.front() <= 0x7Fu && std::isspace(static_cast<unsigned char>(wsv.front())))
            wsv.remove_prefix(1);
        while (!wsv.empty() && wsv.back() <= 0x7Fu && std::isspace(static_cast<unsigned char>(wsv.back())))
            wsv.remove_suffix(1);
        if (wsv.empty()) return std::nullopt;
        std::string out;
        out.reserve(wsv.size());
        for (const wchar_t ch : wsv) out.push_back(ch <= 0x7Fu ? static_cast<char>(ch) : '?');
        return out;
    }

    std::string Lower(std::string_view a_text)
    {
        std::string out(a_text);
        for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return out;
    }

    std::optional<int> ParseBoolOrInt(std::string_view a_text)
    {
        const auto lower = Lower(a_text);
        if (lower == "true" || lower == "yes" || lower == "on") return 1;
        if (lower == "false" || lower == "no" || lower == "off") return 0;
        int value = 0;
        const auto [ptr, ec] = std::from_chars(lower.data(), lower.data() + lower.size(), value);
        if (ec == std::errc{} && ptr == lower.data() + lower.size()) return value;
        return std::nullopt;
    }

    std::optional<std::uint32_t> ParseLimitEdge(std::string_view a_text)
    {
        const auto lower = Lower(a_text);
        if (lower == "0" || lower == "off" || lower == "false" || lower == "none") return 0u;
        if (lower == "1" || lower == "2048" || lower == "2k") return 2048u;
        if (lower == "2" || lower == "1024" || lower == "1k") return 1024u;
        if (lower == "3" || lower == "512") return 512u;
        return std::nullopt;
    }

    // MCM's saved value, else the plugin INI's, else MCM's default, else a_default.
    int Read(const wchar_t* a_mcmKey, const wchar_t* a_pluginKey, int a_default)
    {
        const auto& [saved, plugin, defaults] = Files();
        if (const auto raw = ReadRaw(L"General", a_mcmKey, saved))
            if (const auto value = ParseBoolOrInt(*raw); value && *value >= 0) return *value;
        if (a_pluginKey)
            if (const auto raw = ReadRaw(L"General", a_pluginKey, plugin))
                if (const auto value = ParseBoolOrInt(*raw); value && *value >= 0) return *value;
        if (const auto raw = ReadRaw(L"General", a_mcmKey, defaults))
            if (const auto value = ParseBoolOrInt(*raw); value && *value >= 0) return *value;
        return a_default;
    }

    // MCM "Texture size limit" as a longest edge in pixels: 0 off, 1 2K (8 GB cards), 2 1K (4 to 6 GB cards).
    // Earlier versions had only the 1K switch (MCM bLowVramMode, INI LowVramMode=1); a player who turned it on
    // keeps 1K until choosing in the dropdown. The dropdown's saved value first, then that old switch, then the
    // plugin INI's TextureLimit or old LowVramMode, then MCM's default.
    std::uint32_t TextureLimitEdge()
    {
        const auto& [saved, plugin, defaults] = Files();
        if (const auto raw = ReadRaw(L"General", L"iTextureLimit", saved))
            if (const auto edge = ParseLimitEdge(*raw)) return *edge;
        if (const auto raw = ReadRaw(L"General", L"bLowVramMode", saved))
            if (const auto val = ParseBoolOrInt(*raw); val && *val > 0) return 1024;
        if (const auto raw = ReadRaw(L"General", L"TextureLimit", plugin))
            if (const auto edge = ParseLimitEdge(*raw)) return *edge;
        if (const auto raw = ReadRaw(L"General", L"LowVramMode", plugin))
            if (const auto val = ParseBoolOrInt(*raw); val && *val > 0) return 1024;
        if (const auto raw = ReadRaw(L"General", L"iTextureLimit", defaults))
            if (const auto edge = ParseLimitEdge(*raw)) return *edge;
        return 0;
    }

    // MCM "Start lowering at": how much video memory is left under the line when lowering starts, in MB. The
    // slider's saved value, else the plugin INI's [Budget] Target, else MCM's default; 0 when none is set.
    std::uint32_t StartLoweringMB()
    {
        const auto& [saved, plugin, defaults] = Files();
        if (!saved.empty())
            if (const int value = ::GetPrivateProfileIntW(L"General", L"iStartLoweringMB", -1, saved.c_str()); value > 0)
                return static_cast<std::uint32_t>(value);
        if (!plugin.empty())
            if (const int value = ::GetPrivateProfileIntW(L"Budget", L"Target", -1, plugin.c_str()); value > 0)
                return static_cast<std::uint32_t>(value);
        if (!defaults.empty()) {
            const int value = ::GetPrivateProfileIntW(L"General", L"iStartLoweringMB", 0, defaults.c_str());
            return value > 0 ? static_cast<std::uint32_t>(value) : 0;
        }
        return 0;
    }

    // MCM "No lowering near the player", in game units (0 off): the slider's saved value, else the plugin INI's
    // [LOD] NoLowerRadius, else MCM's default.
    std::uint32_t NoLowerRadius()
    {
        const auto& [saved, plugin, defaults] = Files();
        if (!saved.empty())
            if (const int value = ::GetPrivateProfileIntW(L"General", L"iNoLowerRadius", -1, saved.c_str()); value >= 0)
                return static_cast<std::uint32_t>(value);
        if (!plugin.empty())
            if (const int value = ::GetPrivateProfileIntW(L"LOD", L"NoLowerRadius", -1, plugin.c_str()); value >= 0)
                return static_cast<std::uint32_t>(value);
        if (!defaults.empty()) {
            const int value = ::GetPrivateProfileIntW(L"General", L"iNoLowerRadius", 0, defaults.c_str());
            return value > 0 ? static_cast<std::uint32_t>(value) : 0;
        }
        return 0;
    }

    // The three files' write times and sizes: nothing to re-read while none of them changed.
    std::array<std::uint64_t, 6> Stamp()
    {
        std::array<std::uint64_t, 6> stamp{};
        const auto& files = Files();
        for (std::size_t i = 0; i < files.size(); ++i) {
            WIN32_FILE_ATTRIBUTE_DATA data{};
            if (!files[i].empty() && ::GetFileAttributesExW(files[i].c_str(), GetFileExInfoStandard, &data)) {
                stamp[2 * i] = (static_cast<std::uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
                               data.ftLastWriteTime.dwLowDateTime;
                stamp[2 * i + 1] = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
            }
        }
        return stamp;
    }

    struct WatchState
    {
        // The live switch follows MCM only when it changes there, so F11 can flip it in between.
        int enabled = -1;
        std::uint32_t startLowering = 0;
        std::optional<std::array<std::uint64_t, 6>> read;
    };

    void Apply(WatchState& a_state)
    {
        // Once a second, but the files are parsed again only when one of them changed.
        if (const auto stamp = Stamp(); a_state.read == stamp) return;
        else a_state.read = stamp;

        const bool overlay = Read(L"bShowOverlay", L"ShowOverlay", 0) != 0 && !REL::Module::IsVR();
        // The display needs the frame hook, which the mod only installs when it plans textures.
        if (overlay) FramePump::Start(nullptr);
        g_overlay.store(overlay, std::memory_order_relaxed);
        g_devKeys.store(Read(L"bDevKeys", L"DevKeys", 0) != 0, std::memory_order_relaxed);

        // Apply on/off before TextureLimit so a disabled mod never shrinks textures during startup.
        if (const int now = Read(L"bEnabled", nullptr, 1); now != a_state.enabled) {
            if (a_state.enabled >= 0 || now == 0) Lod::SetActive(now != 0);
            a_state.enabled = now;
        }
        // StarfieldExact pins Target, NoLowerRadius and size limits for source-policy comparisons.
        if (!dtl::GetSettings().starfieldExact) {
            Lod::SetTextureLimit(TextureLimitEdge());
            Lod::SetNoLowerRadius(std::min<std::uint32_t>(NoLowerRadius(), 100000));
            Lod::SetExceptions(Read(L"bExceptions", L"Exceptions", 1) != 0);
            Lod::SetDisableInInteriors(Read(L"bDisableInInteriors", L"DisableInInteriors", 0) != 0);
            if (const auto wanted = StartLoweringMB()) {
                if (const auto mb = std::clamp<std::uint32_t>(wanted, 100, 8192); mb != a_state.startLowering) {
                    dtl::budget::SetTarget(static_cast<std::uint64_t>(mb) << 20);
                    logger::info("Lowering starts {} MB under the line", mb);
                    a_state.startLowering = mb;
                }
            }
        }
    }

    void Watch(WatchState a_state)
    {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            Apply(a_state);
        }
    }

    bool GameFocused()
    {
        DWORD process = 0;
        ::GetWindowThreadProcessId(::GetForegroundWindow(), &process);
        return process == ::GetCurrentProcessId();
    }
}

namespace Controls
{
    void Start()
    {
        WatchState state;
        Apply(state);
        std::thread(Watch, std::move(state)).detach();
    }

    bool HasFixedLimit()
    {
        return !dtl::GetSettings().starfieldExact && TextureLimitEdge() != 0;
    }

    bool ShowOverlay()
    {
        return g_overlay.load(std::memory_order_relaxed);
    }

    void OnFrame()
    {
        const bool down = g_devKeys.load(std::memory_order_relaxed) && (::GetAsyncKeyState(VK_F11) & 0x8000) != 0 &&
                          GameFocused();
        if (down && !g_f11Down) {
            const bool active = Lod::SetActive(!Lod::Active());
            logger::info("F11: Texture LOD {}", active ? "on" : "off");
        }
        g_f11Down = down;
    }
}
