#include "FramePump.h"
#include "Addresses.h"
#include "FrameSource.h"
#include "Lod.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <TlHelp32.h>
#include <dxgi.h>

namespace
{
    // The process's first thread runs the game loop and renders the world. Not the thread loading plugins:
    // f4se_loader loads F4SE from a thread of its own.
    DWORD PrimaryThread()
    {
        DWORD primary = 0;
        ULARGE_INTEGER earliest{ .QuadPart = ~0ull };
        const HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) return 0;
        THREADENTRY32 entry{ .dwSize = sizeof(THREADENTRY32) };
        for (BOOL more = ::Thread32First(snapshot, &entry); more; more = ::Thread32Next(snapshot, &entry)) {
            if (entry.th32OwnerProcessID != ::GetCurrentProcessId()) continue;
            if (const HANDLE thread = ::OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID)) {
                FILETIME created{}, exited{}, kernel{}, user{};
                if (::GetThreadTimes(thread, &created, &exited, &kernel, &user)) {
                    const ULARGE_INTEGER at{ .LowPart = created.dwLowDateTime, .HighPart = created.dwHighDateTime };
                    if (at.QuadPart < earliest.QuadPart) {
                        earliest = at;
                        primary = entry.th32ThreadID;
                    }
                }
                ::CloseHandle(thread);
            }
        }
        ::CloseHandle(snapshot);
        return primary;
    }

    using Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
    // The Present this hook replaced. One table, hooked once, and the swap chain object is never read here. 1.0.3 also
    // hooked the tables the renderer moved to and chose the next Present by the object's table: with other mods
    // hooking Present that could loop (a freeze, or a stack overflow without a crash log) or call another class's
    // Present (Nexus reports and a crash log, 2026-11-04).
    std::atomic<Present> g_next{ nullptr };
    FrameSource g_source;
    std::uintptr_t g_rendererSlot = 0;
    std::atomic<FramePump::Callback> g_callback{};
    std::atomic<FramePump::Draw> g_draw{};
    std::uint64_t g_frame = 0;
    std::atomic_flag g_inFrame = ATOMIC_FLAG_INIT;
    std::atomic<bool> g_started{ false };
    std::atomic<DWORD> g_mainThread{ 0 };
    // For the stall report: what the hook is doing, since when, on which thread.
    std::atomic<const char*> g_step{ nullptr };
    std::atomic<std::uint64_t> g_stepSince{ 0 };
    std::atomic<DWORD> g_stepThread{ 0 };
    // Whether any frame has reached the hook, and when it was started and installed (GetTickCount64), so the
    // log says when no frame ever arrives (2026-11-03: two players' logs, 0 frames, ReShade on one of them).
    std::atomic<bool> g_anyFrame{ false };
    std::atomic<std::uint64_t> g_startedAt{ 0 }, g_installedAt{ 0 };
    // Every call into the hook, and those with a swap chain other than the renderer's: tells "the hooked Present
    // is never called" apart from "it is called for another swap chain".
    std::atomic<std::uint64_t> g_presentCalls{ 0 }, g_otherSwapCalls{ 0 };
    std::atomic<IDXGISwapChain*> g_lastOtherSwap{ nullptr };

    // The file name of the module holding a code or data address, for the log ("?" when none).
    std::string ModuleOf(const void* a_address)
    {
        HMODULE module = nullptr;
        if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                static_cast<LPCWSTR>(a_address), &module) || !module)
            return "?";
        char path[MAX_PATH]{};
        const auto length = ::GetModuleFileNameA(module, path, MAX_PATH);
        return length ? std::filesystem::path(std::string(path, length)).filename().string() : "?";
    }

    IDXGISwapChain* FindSwapChain() noexcept
    {
        // Renderer initialization precedes use; the SEH boundary contains
        // only borrowed reads, no locks, ownership changes or engine calls.
        __try {
            const auto* data = *reinterpret_cast<RE::BSGraphics::RendererData**>(g_rendererSlot);
            return data ? reinterpret_cast<IDXGISwapChain*>(data->renderWindow[0].swapChain) : nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
    }

    // A swap chain's table, or null when the pointer no longer leads to one. For the install and the log, which read
    // swap chains from outside any Present call; one the game just replaced can already be gone.
    void** TableOf(IDXGISwapChain* swap) noexcept
    {
        __try {
            return *reinterpret_cast<void***>(swap);
        } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
    }

    void* SlotOf(void** table, std::size_t index) noexcept
    {
        __try {
            return table ? table[index] : nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
    }

    HRESULT STDMETHODCALLTYPE OnPresent(IDXGISwapChain* swap, UINT interval, UINT flags)
    {
        const auto next = g_next.load(std::memory_order_acquire);
        if (!(flags & DXGI_PRESENT_TEST)) {
            g_presentCalls.fetch_add(1, std::memory_order_relaxed);
            const auto tick = ::GetTickCount64();
            if (g_source.IsFrame(swap, FindSwapChain(), tick)) {
                if (!g_inFrame.test_and_set(std::memory_order_acquire)) {
                    struct FrameGuard
                    {
                        ~FrameGuard()
                        {
                            g_step.store(nullptr, std::memory_order_release);
                            g_inFrame.clear(std::memory_order_release);
                        }
                    } guard;
                    g_stepThread.store(::GetCurrentThreadId(), std::memory_order_relaxed);
                    g_stepSince.store(tick, std::memory_order_relaxed);
                    g_step.store("texture planner frame", std::memory_order_release);
                    g_anyFrame.store(true, std::memory_order_relaxed);
                    ++g_frame;
                    if (const auto callback = g_callback.load(std::memory_order_acquire)) callback(g_frame);
                    if (const auto draw = g_draw.load(std::memory_order_acquire)) draw(swap);
                }
            } else {
                g_otherSwapCalls.fetch_add(1, std::memory_order_relaxed);
                g_lastOtherSwap.store(swap, std::memory_order_relaxed);
            }
        }
        return next(swap, interval, flags);
    }

    // Hooks the swap chain's table. The next Present is published before the table points here.
    bool Install(IDXGISwapChain* swap)
    {
        auto** table = TableOf(swap);
        if (!table) return false;
        const auto existing = reinterpret_cast<Present>(SlotOf(table, 8));
        if (!existing || existing == OnPresent) return false;
        DWORD protection{};
        if (!VirtualProtect(table + 8, sizeof(void*), PAGE_READWRITE, &protection)) return false;
        g_next.store(existing, std::memory_order_release);
        g_source.Start(::GetTickCount64());
        const auto previous = InterlockedCompareExchangePointer(
            reinterpret_cast<PVOID volatile*>(table + 8), reinterpret_cast<void*>(&OnPresent),
            reinterpret_cast<void*>(existing));
        DWORD ignored{};
        VirtualProtect(table + 8, sizeof(void*), protection, &ignored);
        return previous == reinterpret_cast<void*>(existing);
    }

    // A frame hook that never returns stops the game, or the thread presenting
    // menus and loading screens: name the step, so the log shows the cause.
    void Watch()
    {
        std::uint64_t reported = 0;
        bool silenceReported = false;
        const void* standInReported = nullptr;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (const auto* standIn = g_source.StandIn(); standIn != standInReported) {
                standInReported = standIn;
                auto* renderer = FindSwapChain();
                if (standIn)
                    logger::info("Frames now come from swap chain {}: the renderer's swap chain {} (its table in {}) "
                                 "presents through it", standIn, static_cast<const void*>(renderer),
                        renderer && TableOf(renderer) ? ModuleOf(TableOf(renderer)) : std::string("?"));
                else
                    logger::info("Frames come from the renderer's swap chain again");
            }
            const auto* step = g_step.load(std::memory_order_acquire);
            const auto since = g_stepSince.load(std::memory_order_relaxed);
            const auto installed = g_installedAt.load(std::memory_order_relaxed);
            const auto started = g_startedAt.load(std::memory_order_relaxed);
            const auto now = ::GetTickCount64();
            if (!silenceReported && !g_anyFrame.load(std::memory_order_relaxed)) {
                if (installed && now >= installed && now - installed >= 60000) {
                    silenceReported = true;
                    auto* swap = FindSwapChain();
                    auto* other = g_lastOtherSwap.load(std::memory_order_relaxed);
                    logger::warn("No game frame has reached the frame hook in 60 s ({} calls to the hook, {} for another "
                                 "swap chain, the last {} in {}; the renderer's swap chain is now {} in {}): another "
                                 "program presents the image (an overlay, ReShade, ENB or frame generation). Textures "
                                 "follow the game's own detail, and the planner and the performance display stay off",
                        g_presentCalls.load(std::memory_order_relaxed), g_otherSwapCalls.load(std::memory_order_relaxed),
                        static_cast<const void*>(other),
                        other && TableOf(other) ? ModuleOf(TableOf(other)) : std::string("?"),
                        static_cast<const void*>(swap),
                        swap && TableOf(swap) ? ModuleOf(TableOf(swap)) : std::string("?"));
                } else if (!installed && started && now >= started && now - started >= 120000) {
                    silenceReported = true;
                    logger::warn("The frame hook could not be installed in 2 minutes. Textures follow the game's own "
                                 "detail, and the planner and the performance display stay off");
                }
            }
            if (reported && (!step || since != reported)) {
                logger::info("Frame hook free again after {} s", now >= reported ? (now - reported) / 1000 : 0);
                reported = 0;
            }
            if (step && !reported && since && now >= since && now - since >= 3000) {
                reported = since;
                const auto thread = g_stepThread.load(std::memory_order_relaxed);
                const bool main = thread == g_mainThread.load(std::memory_order_relaxed);
                logger::warn("Frame hook stuck for {} s at '{}' on thread {} ({}), texture planner at '{}'",
                    (now - since) / 1000, step, thread, main ? "main thread" : "not the main thread",
                    Lod::PlanStep());
            }
        }
    }
}

namespace FramePump
{
    bool Start(Callback callback)
    {
        if (callback) g_callback.store(callback, std::memory_order_release);
        if (g_started.exchange(true, std::memory_order_acq_rel)) return true;
        g_mainThread.store(PrimaryThread(), std::memory_order_relaxed);
        g_startedAt.store(::GetTickCount64(), std::memory_order_relaxed);
        g_rendererSlot = Addr::RendererDataSlot();
        if (!g_rendererSlot) {
            logger::error("No verified renderer frame source for this runtime");
            g_started.store(false, std::memory_order_release);  // so a later Start does not report success
            return false;
        }
        std::thread([] {
            for (;;) {
                if (auto* swap = FindSwapChain(); swap && Install(swap)) {
                    g_installedAt.store(::GetTickCount64(), std::memory_order_relaxed);
                    // Which program the game's Present goes to: dxgi.dll, or a wrapper's own swap chain.
                    const auto* table = TableOf(swap);
                    logger::info("Frame hook on swap chain {} (its table in {}), Present was {}",
                        static_cast<const void*>(swap), table ? ModuleOf(table) : std::string("?"),
                        ModuleOf(reinterpret_cast<const void*>(g_next.load(std::memory_order_acquire))));
                    if (g_callback.load(std::memory_order_acquire))
                        logger::info("Renderer frame pump installed; configured worker slice, 100-entry visits, gather frame barrier");
                    else
                        logger::info("Renderer frame pump installed without a planner callback");
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }).detach();
        std::thread(Watch).detach();
        return true;
    }

    void SetDraw(Draw draw)
    {
        g_draw.store(draw, std::memory_order_release);
    }

    void Step(const char* what)
    {
        g_step.store(what, std::memory_order_release);
    }

    bool OnMainThread()
    {
        return ::GetCurrentThreadId() == g_mainThread.load(std::memory_order_relaxed);
    }

    std::uint32_t MainThread()
    {
        return g_mainThread.load(std::memory_order_relaxed);
    }
}
