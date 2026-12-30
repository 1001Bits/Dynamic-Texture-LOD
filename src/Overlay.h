#pragma once

struct IDXGISwapChain;

// The performance display (MCM "Show performance display", off by default): the mod page's VRAM bar at the
// top centre, video memory used against the budget, and below it the reading, FPS and whether the mod is on.
// While the mod is on, ticks mark its target and line and its budget state shows. It reads video memory
// itself, so it also works with the mod off or disabled. Dear ImGui on the game's swap chain.
namespace Overlay
{
    // From the Present hook; draws on the main thread's frames only. Sets up on first use; stays off if that fails.
    void Draw(IDXGISwapChain* a_swap);
}
