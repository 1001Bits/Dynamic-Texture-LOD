#pragma once

#include "core/TextureCap.h"

#include <algorithm>
#include <cstdint>

// Load-time size cap (owner, 2026-11-19), as Skyrim's Texture Downscaler caps the load itself. Fallout 4 raises a
// texture's detail only through its two upgrade functions, one for loose files and one for archive chunks. Capped
// there, a texture at its size limit is never read, uploaded or held above it, instead of being raised and lowered
// again a moment later. Pure, for tests; Lod.cpp applies it.
namespace LoadCap
{
    // The largest edge any texture could keep before its name is known: the most generous kind and path rule.
    // 0 when one of them keeps full size.
    inline std::uint32_t MostGenerousEdge(const dtl::cap::Limits& a_limits)
    {
        std::uint32_t edge = 0;
        for (const auto kindEdge : a_limits.edge) {
            if (!kindEdge) return 0;
            edge = std::max(edge, kindEdge);
        }
        for (const auto& rule : a_limits.rules) {
            if (!rule.edge) return 0;
            edge = std::max(edge, rule.edge);
        }
        return edge;
    }

    // Levels to leave off a texture from its size and format alone: never more than its name would give it.
    inline std::uint32_t SizeOnlyLevels(const dtl::cap::Limits& a_limits, std::uint8_t a_format, std::uint32_t a_width,
        std::uint32_t a_height)
    {
        return std::max(dtl::cap::LevelsFor(MostGenerousEdge(a_limits), a_width, a_height),
            dtl::cap::SkipLevelsFor(a_limits.skip, a_format, a_width, a_height));
    }

    // A texture created a_taken levels smaller (TextureShrink): its cap is worked out for the file's own size, and what
    // creation took counts toward it. Worked out from the smaller size instead, a mip skip would be taken twice.
    constexpr std::uint32_t Remaining(std::uint32_t a_levelsForFile, std::uint32_t a_taken)
    {
        return a_levelsForFile > a_taken ? a_levelsForFile - a_taken : 0;
    }

    struct Upgrade
    {
        std::uint32_t level;  // the level to load
        bool          skip;   // nothing to load: the texture already has all the detail its cap allows
    };

    // An upgrade from a_current to a_requested (fewer mips missing), with at least a_floor mips left off.
    constexpr Upgrade Decide(std::uint32_t a_requested, std::uint32_t a_current, std::uint32_t a_floor)
    {
        if (a_requested >= a_floor) return { a_requested, false };
        if (a_floor >= a_current) return { a_current, true };
        return { a_floor, false };
    }
}
