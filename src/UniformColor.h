#pragma once

#include "core/TextureFormat.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

// Detects mathematically uniform solid-color textures (every pixel in mip 0 has the exact same
// color and alpha) so they can be collapsed to 4x4 with zero visual difference.
// Fast path: compares block 1 against block 0 first, rejecting 99%+ of real textures in nanoseconds.
namespace UniformColor
{
    namespace detail
    {
        inline std::uint16_t Read16(const std::byte* a_p) noexcept
        {
            std::uint16_t v = 0;
            std::memcpy(&v, a_p, sizeof(v));
            return v;
        }

        inline std::uint32_t Read32(const std::byte* a_p) noexcept
        {
            std::uint32_t v = 0;
            std::memcpy(&v, a_p, sizeof(v));
            return v;
        }

        inline std::uint64_t Read64(const std::byte* a_p) noexcept
        {
            std::uint64_t v = 0;
            std::memcpy(&v, a_p, sizeof(v));
            return v;
        }

        // BC1 8-byte color block: c0(u16), c1(u16), 16x2-bit indices(u32).
        // When a_allowPunchthroughAlpha is true (BC1), c0 <= c1 puts index 3 into transparent black.
        // In BC2/BC3, the embedded BC1 block is always 4-color opaque mode (a_allowPunchthroughAlpha=false).
        inline bool Bc1BlockUniform(const std::byte* a_blk, bool a_allowPunchthroughAlpha) noexcept
        {
            const std::uint16_t c0 = Read16(a_blk);
            const std::uint16_t c1 = Read16(a_blk + 2);
            const std::uint32_t bits = Read32(a_blk + 4);
            // All 16 2-bit indices identical -> always single color regardless of c0/c1.
            if (bits == 0x00000000u || bits == 0x55555555u || bits == 0xAAAAAAAAu || bits == 0xFFFFFFFFu) {
                return true;
            }
            if (c0 != c1) return false;
            if (!a_allowPunchthroughAlpha) return true;
            // c0 == c1 in BC1 (3-color + transparent black at index 3): uniform iff NO texel uses index 3.
            // A 2-bit index is 3 iff both bits are 1: ((bits & 0x55555555u) & ((bits >> 1) & 0x55555555u)) != 0.
            return ((bits & (bits >> 1)) & 0x55555555u) == 0u;
        }

        // BC4 8-byte single-channel block (also BC3 alpha & each half of BC5): a0(u8), a1(u8), 16x3-bit indices(48b).
        inline bool Bc4BlockUniform(const std::byte* a_blk) noexcept
        {
            const std::uint8_t a0 = static_cast<std::uint8_t>(a_blk[0]);
            const std::uint8_t a1 = static_cast<std::uint8_t>(a_blk[1]);
            const std::uint64_t raw = Read64(a_blk);
            const std::uint64_t indices = raw >> 16;  // 48 bits = 16 x 3-bit indices
            const std::uint64_t first = indices & 7ull;
            // All 16 3-bit indices equal (0x0000249249249249 has bit 0 set in each 3-bit lane).
            if (indices == first * 0x0000249249249249ull) return true;
            if (a0 != a1) return false;
            // a0 == a1 uses the 6-value mode: indices 0..5 all decode to a0, index 6 = 0, index 7 = 255.
            // Uniform iff every 3-bit index decodes to a0 (no index 6 unless a0==0, no index 7 unless a0==255).
            for (int i = 0; i < 16; ++i) {
                const auto idx = static_cast<std::uint32_t>((indices >> (i * 3)) & 7ull);
                if (idx == 6u && a0 != 0u) return false;
                if (idx == 7u && a0 != 255u) return false;
            }
            return true;
        }

        // BC2 8-byte explicit 4-bit alpha block: 16x4-bit nibbles.
        inline bool Bc2AlphaUniform(const std::byte* a_blk) noexcept
        {
            const std::uint64_t raw = Read64(a_blk);
            const std::uint64_t nib = raw & 0xFull;
            return raw == nib * 0x1111111111111111ull;
        }

        inline bool AllBlocksEqual8(const std::byte* a_data, std::size_t a_blockCount) noexcept
        {
            const std::uint64_t b0 = Read64(a_data);
            for (std::size_t i = 1; i < a_blockCount; ++i) {
                if (Read64(a_data + i * 8) != b0) return false;
            }
            return true;
        }

        inline bool AllBlocksEqual16(const std::byte* a_data, std::size_t a_blockCount) noexcept
        {
            const std::uint64_t lo = Read64(a_data);
            const std::uint64_t hi = Read64(a_data + 8);
            for (std::size_t i = 1; i < a_blockCount; ++i) {
                const auto* p = a_data + i * 16;
                if (Read64(p) != lo || Read64(p + 8) != hi) return false;
            }
            return true;
        }
    }

    // Maximum mips to drop to bring a texture down to 4x4 (or min side 4 with 4-alignment for BCn).
    // Returns 0 if already <= 4 on either side, unsupported, or single-mip.
    constexpr std::uint32_t CollapseLevels(std::uint32_t a_width, std::uint32_t a_height,
        std::uint32_t a_mipCount, std::uint8_t a_format) noexcept
    {
        if (!TextureFormat::IsSupported(a_format) || a_width <= 4 || a_height <= 4 || a_mipCount <= 1) return 0;
        const bool block = TextureFormat::IsBlockCompressed(a_format);
        std::uint32_t best = 0;
        for (std::uint32_t levels = 1; levels < a_mipCount && levels < 16; ++levels) {
            const auto w = a_width >> levels;
            const auto h = a_height >> levels;
            if (w < 4 || h < 4) break;
            if (block && ((w & 3u) || (h & 3u))) continue;
            best = levels;
        }
        return best;
    }

    // Returns true iff every pixel in mip 0 is mathematically identical (exact uniform color + alpha).
    // Conservative: returns false for unsupported/complex formats (e.g. BC6H/BC7) rather than risk false positives.
    inline bool IsUniformMip0(const void* a_data, std::size_t a_size, std::uint8_t a_format,
        std::uint32_t a_width, std::uint32_t a_height) noexcept
    {
        if (!a_data || a_width <= 4 || a_height <= 4) return false;
        const auto mip0 = TextureFormat::MipBytes(a_format, a_width, a_height);
        if (mip0 == 0 || a_size < mip0) return false;
        const auto* bytes = static_cast<const std::byte*>(a_data);

        // BC1 (70, 71, 72): 8-byte blocks
        if (a_format >= 70 && a_format <= 72) {
            const std::size_t blocks = static_cast<std::size_t>(mip0 / 8);
            if (blocks < 2) return false;
            // Fast fail on block 1 before inspecting block 0 internals.
            if (detail::Read64(bytes) != detail::Read64(bytes + 8)) return false;
            if (!detail::Bc1BlockUniform(bytes, true)) return false;
            return detail::AllBlocksEqual8(bytes, blocks);
        }
        // BC4 (79, 80, 81): 8-byte blocks
        if (a_format >= 79 && a_format <= 81) {
            const std::size_t blocks = static_cast<std::size_t>(mip0 / 8);
            if (blocks < 2) return false;
            if (detail::Read64(bytes) != detail::Read64(bytes + 8)) return false;
            if (!detail::Bc4BlockUniform(bytes)) return false;
            return detail::AllBlocksEqual8(bytes, blocks);
        }
        // BC2 (73, 74, 75): 16-byte blocks (8B alpha + 8B BC1 4-color)
        if (a_format >= 73 && a_format <= 75) {
            const std::size_t blocks = static_cast<std::size_t>(mip0 / 16);
            if (blocks < 2) return false;
            if (detail::Read64(bytes) != detail::Read64(bytes + 16) ||
                detail::Read64(bytes + 8) != detail::Read64(bytes + 24)) return false;
            if (!detail::Bc2AlphaUniform(bytes) || !detail::Bc1BlockUniform(bytes + 8, false)) return false;
            return detail::AllBlocksEqual16(bytes, blocks);
        }
        // BC3 (76, 77, 78): 16-byte blocks (8B BC4 alpha + 8B BC1 4-color)
        if (a_format >= 76 && a_format <= 78) {
            const std::size_t blocks = static_cast<std::size_t>(mip0 / 16);
            if (blocks < 2) return false;
            if (detail::Read64(bytes) != detail::Read64(bytes + 16) ||
                detail::Read64(bytes + 8) != detail::Read64(bytes + 24)) return false;
            if (!detail::Bc4BlockUniform(bytes) || !detail::Bc1BlockUniform(bytes + 8, false)) return false;
            return detail::AllBlocksEqual16(bytes, blocks);
        }
        // BC5 (82, 83, 84): 16-byte blocks (two BC4 channels: normal maps _n.dds & specular _s.dds)
        if (a_format >= 82 && a_format <= 84) {
            const std::size_t blocks = static_cast<std::size_t>(mip0 / 16);
            if (blocks < 2) return false;
            if (detail::Read64(bytes) != detail::Read64(bytes + 16) ||
                detail::Read64(bytes + 8) != detail::Read64(bytes + 24)) return false;
            if (!detail::Bc4BlockUniform(bytes) || !detail::Bc4BlockUniform(bytes + 8)) return false;
            return detail::AllBlocksEqual16(bytes, blocks);
        }
        // Uncompressed 32-bit RGBA/BGRA/BGRX (28, 29, 87, 88, 91)
        if (a_format == 28 || a_format == 29 || a_format == 87 || a_format == 88 || a_format == 91) {
            const std::size_t pixels = static_cast<std::size_t>(mip0 / 4);
            if (pixels < 2) return false;
            const std::uint32_t p0 = detail::Read32(bytes);
            if (detail::Read32(bytes + 4) != p0) return false;
            for (std::size_t i = 2; i < pixels; ++i) {
                if (detail::Read32(bytes + i * 4) != p0) return false;
            }
            return true;
        }
        // Uncompressed 8-bit R8/A8 (60..65)
        if (a_format >= 60 && a_format <= 65) {
            const std::size_t pixels = static_cast<std::size_t>(mip0);
            if (pixels < 2) return false;
            const std::byte b0 = bytes[0];
            if (bytes[1] != b0) return false;
            for (std::size_t i = 2; i < pixels; ++i) {
                if (bytes[i] != b0) return false;
            }
            return true;
        }
        return false;
    }
}
