#pragma once

#include <atomic>
#include <cstdint>

// Which Present calls are the game's frames. A wrapper such as ReShade gives the renderer a swap chain of its own and
// presents through the real one, so the hook never sees the renderer's (2026-11-03: 33245 calls in 60 s, not one frame,
// and textures only ever went down). After a second without a frame, the swap chain still presenting stands in for the
// renderer's, until the renderer's reaches the hook again. Compares pointers only: the objects are never read.
class FrameSource
{
public:
    void Start(std::uint64_t a_now) { _lastFrame.store(a_now, std::memory_order_relaxed); }

    bool IsFrame(const void* a_swap, const void* a_renderer, std::uint64_t a_now)
    {
        const auto last = _lastFrame.load(std::memory_order_relaxed);
        if (a_swap == a_renderer) {
            _standIn.store(nullptr, std::memory_order_relaxed);
        } else if (a_swap != _standIn.load(std::memory_order_relaxed)) {
            if (a_now <= last || a_now - last < kSilenceMs) return false;
            _standIn.store(a_swap, std::memory_order_relaxed);
        }
        if (a_now > last) _lastFrame.store(a_now, std::memory_order_relaxed);
        return true;
    }

    const void* StandIn() const { return _standIn.load(std::memory_order_relaxed); }

private:
    static constexpr std::uint64_t kSilenceMs = 1000;

    std::atomic<const void*>   _standIn{ nullptr };
    std::atomic<std::uint64_t> _lastFrame{ 0 };
};
