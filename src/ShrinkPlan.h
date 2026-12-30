#pragma once

#include "core/TextureFormat.h"

#include <cstdint>

// Texture Downscaler's way of capping a texture (owner, 2026-11-19: "it should be like texture downscaler"): the
// game is shown a smaller texture when it creates one, its top mips left out, so they are never uploaded or kept,
// and for archive textures never read. Pure, for tests; TextureShrink.cpp applies it.
namespace ShrinkPlan
{
    // Of the levels the size rules want off a width x height texture, the most that can go: at least one mip kept,
    // both sides at least 4, and for block-compressed formats both sides of the new top level multiples of 4.
    constexpr std::uint32_t Feasible(std::uint32_t a_wanted, std::uint32_t a_width, std::uint32_t a_height,
        std::uint32_t a_mipCount, std::uint8_t a_format)
    {
        if (!TextureFormat::IsSupported(a_format)) return 0;
        const bool block = TextureFormat::IsBlockCompressed(a_format);
        for (auto levels = a_wanted; levels > 0; --levels) {
            if (levels >= a_mipCount || levels >= 16) continue;
            const auto width = a_width >> levels, height = a_height >> levels;
            if (width < 4 || height < 4) continue;
            if (block && ((width & 3u) || (height & 3u))) continue;
            return levels;
        }
        return 0;
    }

    // Bytes of the top a_levels mips: where the smaller texture's data starts in the file's.
    constexpr std::uint64_t SkippedBytes(std::uint8_t a_format, std::uint32_t a_width, std::uint32_t a_height,
        std::uint32_t a_levels)
    {
        return TextureFormat::ChainBytes(a_format, a_width, a_height, 0, a_levels);
    }

    // An archive texture's chunk, as BSTextureStreamer::ChunkDesc: one zlib block of whole mips.
    struct Chunk
    {
        std::uint64_t offset;      // 00 in the archive
        std::uint32_t size;        // 08 compressed
        std::uint32_t unpacked;    // 0C
        std::uint16_t mipFirst;    // 10
        std::uint16_t mipLast;     // 12
        std::uint32_t pad;         // 14
    };
    static_assert(sizeof(Chunk) == 0x18);

    struct Trim
    {
        std::uint32_t dropped = 0;  // chunks wholly above the new top mip
        std::uint64_t skip = 0;     // bytes before the new top mip in the first kept chunk
        bool          ok = false;
    };

    // Takes a_levels mips off an archive texture's chunk table in place: drops the chunks that hold only those
    // mips, shifts the rest to the front and numbers their mips from the new top. A chunk that holds mips on both
    // sides is kept whole: the reader skips `skip` bytes of it. Refuses (and leaves the table alone) unless every
    // chunk holds exactly the mips it says, so the byte counts are certain.
    constexpr Trim TrimChunks(Chunk* a_chunks, std::uint32_t a_count, std::uint32_t a_levels, std::uint8_t a_format,
        std::uint32_t a_width, std::uint32_t a_height, std::uint32_t a_mipCount)
    {
        Trim result{};
        if (!a_levels || !a_count || a_count > 16) return result;
        std::uint32_t expected = 0;
        for (std::uint32_t i = 0; i < a_count; ++i) {
            const auto& chunk = a_chunks[i];
            if (chunk.mipFirst != expected || chunk.mipLast < chunk.mipFirst || chunk.mipLast >= a_mipCount ||
                chunk.unpacked != TextureFormat::ChainBytes(a_format, a_width, a_height, chunk.mipFirst,
                                      chunk.mipLast - chunk.mipFirst + 1u))
                return result;
            expected = chunk.mipLast + 1u;
        }
        if (expected != a_mipCount) return result;
        std::uint32_t first = 0;
        while (first < a_count && a_chunks[first].mipLast < a_levels) ++first;
        if (first == a_count) return result;
        result.dropped = first;
        result.skip = TextureFormat::ChainBytes(a_format, a_width, a_height, a_chunks[first].mipFirst,
            a_levels > a_chunks[first].mipFirst ? a_levels - a_chunks[first].mipFirst : 0);
        for (std::uint32_t i = 0; i + first < a_count; ++i) {
            auto chunk = a_chunks[i + first];
            chunk.mipFirst = static_cast<std::uint16_t>(chunk.mipFirst > a_levels ? chunk.mipFirst - a_levels : 0);
            chunk.mipLast = static_cast<std::uint16_t>(chunk.mipLast - a_levels);
            a_chunks[i] = chunk;
        }
        result.ok = true;
        return result;
    }

    // Whether a_size bytes of mip data hold the file's whole chain, so that skipping its top mips stays inside it.
    constexpr bool Fits(std::uint64_t a_size, std::uint8_t a_format, std::uint32_t a_width, std::uint32_t a_height,
        std::uint32_t a_mipCount)
    {
        return a_size >= TextureFormat::ChainBytes(a_format, a_width, a_height, 0, a_mipCount);
    }
}
