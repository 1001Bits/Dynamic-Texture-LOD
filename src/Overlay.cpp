#include "Overlay.h"
#include "FramePump.h"
#include "Lod.h"
#include "core/BudgetMode.h"
#include "core/VramMonitor.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>

namespace
{
    bool g_ready = false, g_failed = false, g_skipNoted = false, g_drawNoted = false;  // render thread only
    ID3D11Device* g_device = nullptr;  // non-owning identity of the device ImGui initialized against
    ImFont* g_title = nullptr;
    ImFont* g_body = nullptr;
    LARGE_INTEGER g_frequency{}, g_last{}, g_lastQuery{};
    float g_fps = 0.0f;
    // The display reads video memory itself, so it works with the mod off or disabled.
    IDXGIAdapter3* g_adapter = nullptr;
    std::uint64_t g_usage = 0, g_budget = 0;

    template <class T>
    void Release(T*& a_object)
    {
        if (a_object) a_object->Release();
        a_object = nullptr;
    }

    void Shutdown()
    {
        if (g_ready) {
            ImGui_ImplDX11_Shutdown();
            ImGui::DestroyContext();
            g_ready = false;
        }
        Release(g_adapter);
        g_device = nullptr;
        g_title = g_body = nullptr;
    }

    bool Init(ID3D11Device* a_device)
    {
        if (!a_device) return false;
        ID3D11DeviceContext* context = nullptr;
        a_device->GetImmediateContext(&context);
        if (!context) return false;
        IDXGIDevice* dxgi = nullptr;
        if (SUCCEEDED(a_device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi))) && dxgi) {
            IDXGIAdapter* adapter = nullptr;
            if (SUCCEEDED(dxgi->GetAdapter(&adapter)) && adapter)
                adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&g_adapter));
            Release(adapter);
            Release(dxgi);
        }
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        // Windows' own bold faces; ImGui's built-in font when they are missing.
        wchar_t windows[MAX_PATH]{};
        const auto winLen = ::GetWindowsDirectoryW(windows, MAX_PATH);
        const auto fonts = winLen ? (std::filesystem::path(windows) / L"Fonts") : std::filesystem::path{};
        const auto load = [&](const wchar_t* a_file, float a_size) -> ImFont* {
            if (fonts.empty()) return nullptr;
            const auto path = fonts / a_file;
            std::error_code ec;
            if (!std::filesystem::exists(path, ec)) return nullptr;
            const auto u8 = path.u8string();
            const std::string utf8(reinterpret_cast<const char*>(u8.data()), u8.size());
            return io.Fonts->AddFontFromFileTTF(utf8.c_str(), a_size);
        };
        g_title = load(L"seguibl.ttf", 64.0f);
        g_body = load(L"segoeuib.ttf", 32.0f);
        if (!g_title || !g_body) g_title = g_body = io.Fonts->AddFontDefault();
        const bool ready = ImGui_ImplDX11_Init(a_device, context);  // keeps its own references
        if (ready) {
            g_device = a_device;
        } else {
            ImGui::DestroyContext();
            Release(g_adapter);
            g_title = g_body = nullptr;
        }
        Release(context);
        return ready;
    }

    // The pipeline stages the ImGui backend clears without restoring: Fallout 4's god rays tessellate.
    struct ShaderStages
    {
        ID3D11HullShader* hull = nullptr;
        ID3D11DomainShader* domain = nullptr;
        ID3D11ComputeShader* compute = nullptr;
        ID3D11ClassInstance* hullInstances[256]{};
        ID3D11ClassInstance* domainInstances[256]{};
        ID3D11ClassInstance* computeInstances[256]{};
        UINT hullCount = 256, domainCount = 256, computeCount = 256;

        void Save(ID3D11DeviceContext* a_context)
        {
            a_context->HSGetShader(&hull, hullInstances, &hullCount);
            a_context->DSGetShader(&domain, domainInstances, &domainCount);
            a_context->CSGetShader(&compute, computeInstances, &computeCount);
        }

        void Restore(ID3D11DeviceContext* a_context)
        {
            a_context->HSSetShader(hull, hullInstances, hullCount);
            a_context->DSSetShader(domain, domainInstances, domainCount);
            a_context->CSSetShader(compute, computeInstances, computeCount);
            Release(hull);
            Release(domain);
            Release(compute);
            for (UINT i = 0; i < hullCount; ++i) Release(hullInstances[i]);
            for (UINT i = 0; i < domainCount; ++i) Release(domainInstances[i]);
            for (UINT i = 0; i < computeCount; ++i) Release(computeInstances[i]);
        }
    };

    // White text with a black outline, centred on a_x, so it reads over any scene.
    void Outlined(ImDrawList* a_draw, ImFont* a_font, float a_size, float a_x, float a_y, const char* a_text)
    {
        const auto size = a_font->CalcTextSizeA(a_size, FLT_MAX, 0.0f, a_text);
        const ImVec2 at{ a_x - size.x * 0.5f, a_y };
        const float o = std::max(1.0f, a_size / 16.0f);
        for (const auto& d : { ImVec2{ -o, 0 }, ImVec2{ o, 0 }, ImVec2{ 0, -o }, ImVec2{ 0, o }, ImVec2{ -o, -o },
                               ImVec2{ o, o }, ImVec2{ -o, o }, ImVec2{ o, -o } })
            a_draw->AddText(a_font, a_size, { at.x + d.x, at.y + d.y }, IM_COL32(0, 0, 0, 255), a_text);
        a_draw->AddText(a_font, a_size, at, IM_COL32(245, 245, 245, 255), a_text);
    }

    void DrawPanel(float a_width, float a_height)
    {
        const float s = a_height / 1080.0f;
        // The mod's target and line, and its budget state, only while it is on.
        const bool active = Lod::Active();
        const auto budget = active ? dtl::budget::Current() : dtl::Budget{};
        auto* draw = ImGui::GetForegroundDrawList();
        const float width = 560.0f * s, height = 32.0f * s, rounding = 7.0f * s;
        const ImVec2 min{ (a_width - width) * 0.5f, 74.0f * s };
        const ImVec2 max{ min.x + width, min.y + height };
        Outlined(draw, g_title, 44.0f * s, a_width * 0.5f, min.y - 52.0f * s, "VRAM");
        draw->AddRectFilled(min, max, IM_COL32(32, 32, 32, 235), rounding);
        if (g_budget) {
            const auto at = [&](std::uint64_t a_bytes) {
                return min.x + width * std::clamp(static_cast<float>(a_bytes) / static_cast<float>(g_budget), 0.0f, 1.0f);
            };
            draw->AddRectFilled(min, { at(g_usage), max.y }, IM_COL32(214, 38, 38, 255), rounding);
            for (const auto marker : { budget.target, budget.line })
                if (marker) draw->AddLine({ at(marker), min.y + 3.0f * s }, { at(marker), max.y - 3.0f * s },
                                          IM_COL32(245, 245, 245, 210), 2.0f * s);
        }
        draw->AddRect(min, max, IM_COL32(0, 0, 0, 255), rounding, 0, 4.0f * s);
        constexpr double GB = 1024.0 * 1024.0 * 1024.0;
        const auto state = active && budget.osBudget ? std::format("   {}", dtl::ModeName(budget.mode)) : std::string{};
        const auto line = g_budget ?
            std::format("{:.1f} / {:.1f} GB{}   {:.0f} FPS   mod {}", g_usage / GB, g_budget / GB, state, g_fps,
                active ? "on" : "off") :
            std::format("no reading   {:.0f} FPS   mod {}", g_fps, active ? "on" : "off");
        Outlined(draw, g_body, 22.0f * s, a_width * 0.5f, max.y + 8.0f * s, line.c_str());
    }
}

namespace Overlay
{
    void Draw(IDXGISwapChain* a_swap)
    {
        if (g_failed || !a_swap) return;
        // Menus and loading screens are presented by another thread while the main thread may use the device
        // context: drawing there froze the game (2026-10-30). The main thread renders the world.
        if (!FramePump::OnMainThread()) {
            if (!g_skipNoted)
                logger::info("Performance display skips frames of thread {}, it draws on the main thread {} only",
                    ::GetCurrentThreadId(), FramePump::MainThread());
            g_skipNoted = true;
            return;
        }
        if (!g_drawNoted) logger::info("Performance display drawing on the main thread {}", ::GetCurrentThreadId());
        g_drawNoted = true;
        FramePump::Step("performance display: setup");
        ID3D11Texture2D* back = nullptr;
        if (FAILED(a_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) || !back) return;
        D3D11_TEXTURE2D_DESC desc{};
        back->GetDesc(&desc);
        ID3D11Device* device = nullptr;
        back->GetDevice(&device);
        if (!device || desc.Width == 0 || desc.Height == 0) {
            Release(device);
            Release(back);
            return;
        }
        if (g_ready && device != g_device) {
            Shutdown();
        }
        if (!g_ready && !(g_ready = Init(device))) {
            g_failed = true;
            logger::warn("Performance display unavailable: no Direct3D 11 device for ImGui");
            Release(device);
            Release(back);
            return;
        }
        LARGE_INTEGER now{};
        ::QueryPerformanceCounter(&now);
        if (!g_frequency.QuadPart) ::QueryPerformanceFrequency(&g_frequency);
        const float delta = g_last.QuadPart ?
            static_cast<float>(now.QuadPart - g_last.QuadPart) / static_cast<float>(g_frequency.QuadPart) : 1.0f / 60.0f;
        g_last = now;
        const float clamped = std::clamp(delta, 0.0001f, 1.0f);
        g_fps = g_fps > 0.0f ? g_fps * 0.95f + 0.05f / clamped : 1.0f / clamped;
        // Prefer VramMonitor's latest reading when active so AsyncSampling keeps DXGI off the render thread;
        // fall back to a 4 Hz direct query only when the monitor has no reading (e.g. mod off/disabled).
        const auto monitored = Lod::Active() ? dtl::vram::Latest() : dtl::vram::Reading{};
        if (monitored.budget) {
            g_usage = monitored.usage;
            g_budget = monitored.budget;
        } else if (g_adapter && (now.QuadPart - g_lastQuery.QuadPart) * 4 >= g_frequency.QuadPart) {
            FramePump::Step("performance display: video memory reading");
            DXGI_QUERY_VIDEO_MEMORY_INFO info{};
            if (SUCCEEDED(g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
                g_usage = info.CurrentUsage;
                g_budget = info.Budget;
            }
            g_lastQuery = now;
        }
        FramePump::Step("performance display: draw");

        ID3D11RenderTargetView* target = nullptr;
        ID3D11DeviceContext* context = nullptr;
        device->GetImmediateContext(&context);
        // A view each frame: holding the back buffer would make the game's ResizeBuffers fail.
        if (context && SUCCEEDED(device->CreateRenderTargetView(back, nullptr, &target)) && target) {
            auto& io = ImGui::GetIO();
            io.DisplaySize = { static_cast<float>(desc.Width), static_cast<float>(desc.Height) };
            io.DeltaTime = clamped;
            ImGui_ImplDX11_NewFrame();
            ImGui::NewFrame();
            DrawPanel(io.DisplaySize.x, io.DisplaySize.y);
            ImGui::Render();
            FramePump::Step("performance display: render");
            // The ImGui backend restores what it changes except the render targets and the hull, domain and
            // compute shaders, which it clears (imgui_impl_dx11.cpp 1.91.9 lines 134-136): keep the game's.
            ID3D11RenderTargetView* saved[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
            ID3D11DepthStencilView* savedDepth = nullptr;
            context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, saved, &savedDepth);
            ShaderStages stages;
            stages.Save(context);
            context->OMSetRenderTargets(1, &target, nullptr);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            stages.Restore(context);
            context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, saved, savedDepth);
            for (auto*& view : saved) Release(view);
            Release(savedDepth);
        }
        Release(context);
        Release(target);
        Release(device);
        Release(back);
    }
}
