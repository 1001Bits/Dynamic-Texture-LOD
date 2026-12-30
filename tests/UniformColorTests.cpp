#include "../src/UniformColor.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

namespace
{
    std::vector<std::byte> Repeat(const std::vector<std::uint8_t>& a_block, std::size_t a_count)
    {
        std::vector<std::byte> out(a_block.size() * a_count);
        for (std::size_t i = 0; i < a_count; ++i) {
            std::memcpy(out.data() + i * a_block.size(), a_block.data(), a_block.size());
        }
        return out;
    }

    void TestCollapseLevels()
    {
        // Square power-of-two -> exact 4x4
        assert(UniformColor::CollapseLevels(2048, 2048, 12, 71) == 9);  // 2048 >> 9 = 4
        assert(UniformColor::CollapseLevels(1024, 1024, 11, 83) == 8);  // 1024 >> 8 = 4
        assert(UniformColor::CollapseLevels(512, 512, 10, 77) == 7);    // 512 >> 7 = 4
        assert(UniformColor::CollapseLevels(64, 64, 7, 71) == 4);       // 64 >> 4 = 4
        // Non-square -> keeps smaller side at 4, larger side 4-aligned
        assert(UniformColor::CollapseLevels(2048, 1024, 12, 71) == 8);  // 8x4
        // Already 4x4 or single mip -> 0
        assert(UniformColor::CollapseLevels(4, 4, 3, 71) == 0);
        assert(UniformColor::CollapseLevels(1024, 1024, 1, 71) == 0);
        // Partial mip chain (e.g. 1024x1024 with only 5 mips -> max drop 4 -> 64x64)
        assert(UniformColor::CollapseLevels(1024, 1024, 5, 71) == 4);
    }

    void TestBc1()
    {
        // 16x16 BC1 = 16 blocks of 8 bytes = 128 bytes
        // Uniform via c0 == c1, no index 3 (bits = 0x55550000 -> indices 0 and 1 only)
        auto uni1 = Repeat({ 0x1F, 0x00, 0x1F, 0x00, 0x00, 0x00, 0x55, 0x55 }, 16);
        assert(UniformColor::IsUniformMip0(uni1.data(), uni1.size(), 71, 16, 16));

        // Non-uniform: c0 == c1 with a single texel using index 3 (transparent black!)
        auto punch = Repeat({ 0x1F, 0x00, 0x1F, 0x00, 0x03, 0x00, 0x00, 0x00 }, 16);
        assert(!UniformColor::IsUniformMip0(punch.data(), punch.size(), 71, 16, 16));

        // Uniform: c0 == c1 with ALL texels index 3 (all transparent black)
        auto allTrans = Repeat({ 0x1F, 0x00, 0x1F, 0x00, 0xFF, 0xFF, 0xFF, 0xFF }, 16);
        assert(UniformColor::IsUniformMip0(allTrans.data(), allTrans.size(), 71, 16, 16));

        // Uniform: c0 != c1 but all indices identical (0xAAAAAAAA)
        auto sameIdx = Repeat({ 0xFF, 0xFF, 0x00, 0x00, 0xAA, 0xAA, 0xAA, 0xAA }, 16);
        assert(UniformColor::IsUniformMip0(sameIdx.data(), sameIdx.size(), 71, 16, 16));

        // Non-uniform: c0 != c1 and mixed indices
        auto mixed = Repeat({ 0xFF, 0xFF, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00 }, 16);
        assert(!UniformColor::IsUniformMip0(mixed.data(), mixed.size(), 71, 16, 16));

        // Single differing block at the very last block -> rejected!
        auto lastDiff = uni1;
        lastDiff[lastDiff.size() - 8] = std::byte{ 0x00 };
        assert(!UniformColor::IsUniformMip0(lastDiff.data(), lastDiff.size(), 71, 16, 16));

        // Truncated buffer -> rejected!
        assert(!UniformColor::IsUniformMip0(uni1.data(), uni1.size() - 1, 71, 16, 16));
    }

    void TestBc3AndBc5()
    {
        // BC3: 8B BC4 alpha (a0=255, a1=255, all 0) + 8B BC1 color (c0=c1, bits=0x03 valid in BC3 4-color mode!)
        auto bc3 = Repeat({ 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0x1F, 0x00, 0x1F, 0x00, 0x03, 0, 0, 0 }, 16);
        assert(UniformColor::IsUniformMip0(bc3.data(), bc3.size(), 77, 16, 16));

        // BC3 with non-uniform alpha (a0=128, a1=128, one texel index 6 = 0!)
        auto bc3BadA = Repeat({ 0x80, 0x80, 0x06, 0, 0, 0, 0, 0, 0x1F, 0x00, 0x1F, 0x00, 0, 0, 0, 0 }, 16);
        assert(!UniformColor::IsUniformMip0(bc3BadA.data(), bc3BadA.size(), 77, 16, 16));

        // BC5 flat normal map (both channels constant 128, all index 0)
        auto bc5 = Repeat({ 0x80, 0x80, 0, 0, 0, 0, 0, 0, 0x80, 0x80, 0, 0, 0, 0, 0, 0 }, 16);
        assert(UniformColor::IsUniformMip0(bc5.data(), bc5.size(), 83, 16, 16));

        // BC5 second channel non-uniform (a0=200, a1=50, mixed indices)
        auto bc5Bad = Repeat({ 0x80, 0x80, 0, 0, 0, 0, 0, 0, 0xC8, 0x32, 0x01, 0, 0, 0, 0, 0 }, 16);
        assert(!UniformColor::IsUniformMip0(bc5Bad.data(), bc5Bad.size(), 83, 16, 16));

        // BC2 uniform alpha (all nibbles 0xF) + uniform color
        auto bc2 = Repeat({ 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x20, 0x00, 0x20, 0x00, 0, 0, 0, 0 }, 16);
        assert(UniformColor::IsUniformMip0(bc2.data(), bc2.size(), 74, 16, 16));

        auto bc2BadA = Repeat({ 0xFE, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x20, 0x00, 0x20, 0x00, 0, 0, 0, 0 }, 16);
        assert(!UniformColor::IsUniformMip0(bc2BadA.data(), bc2BadA.size(), 74, 16, 16));
    }

    void TestUncompressedAndConservative()
    {
        // 8x8 RGBA8 (format 28) = 64 pixels x 4 bytes = 256 bytes
        auto rgba = Repeat({ 0x10, 0x20, 0x30, 0xFF }, 64);
        assert(UniformColor::IsUniformMip0(rgba.data(), rgba.size(), 28, 8, 8));
        rgba[255] = std::byte{ 0xFE };
        assert(!UniformColor::IsUniformMip0(rgba.data(), rgba.size(), 28, 8, 8));

        // 8x8 R8 (format 61)
        auto r8 = Repeat({ 0x7F }, 64);
        assert(UniformColor::IsUniformMip0(r8.data(), r8.size(), 61, 8, 8));
        r8[33] = std::byte{ 0x7E };
        assert(!UniformColor::IsUniformMip0(r8.data(), r8.size(), 61, 8, 8));

        // BC7 (98) conservatively returns false
        auto bc7 = Repeat({ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, 16);
        assert(!UniformColor::IsUniformMip0(bc7.data(), bc7.size(), 98, 16, 16));
    }
}

int main()
{
    TestCollapseLevels();
    TestBc1();
    TestBc3AndBc5();
    TestUncompressedAndConservative();
    std::cout << "UniformColor tests passed\n";
    return 0;
}
