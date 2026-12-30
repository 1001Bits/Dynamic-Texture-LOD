#include "../src/ShrinkPlan.h"

#include <array>
#include <cassert>
#include <cstdio>

int main()
{
    // 4K BC1 with a full chain: as many halvings as wanted, three halvings is 512.
    static_assert(ShrinkPlan::Feasible(2, 4096, 4096, 13, 71) == 2);
    static_assert(ShrinkPlan::Feasible(3, 4096, 4096, 13, 71) == 3);
    // Beyond the game's own three: an 8K texture to 512 is four.
    static_assert(ShrinkPlan::Feasible(4, 8192, 8192, 14, 71) == 4);
    // At least one mip kept, sides at least 4.
    static_assert(ShrinkPlan::Feasible(5, 64, 64, 3, 71) == 2);
    static_assert(ShrinkPlan::Feasible(6, 64, 64, 7, 71) == 4);
    static_assert(ShrinkPlan::Feasible(1, 4096, 4096, 1, 71) == 0);  // no mips: nothing to drop
    // Block-compressed sides must stay multiples of 4: 1000 -> 500 -> 250 stops at one halving.
    static_assert(ShrinkPlan::Feasible(2, 1000, 1000, 10, 71) == 1);
    // Uncompressed: no alignment rule.
    static_assert(ShrinkPlan::Feasible(2, 1000, 1000, 10, 28) == 2);
    // Unsupported formats are left alone.
    static_assert(ShrinkPlan::Feasible(2, 4096, 4096, 13, 0) == 0);
    static_assert(ShrinkPlan::Feasible(0, 4096, 4096, 13, 71) == 0);

    // The data of the smaller texture starts after the dropped mips.
    static_assert(ShrinkPlan::SkippedBytes(71, 4096, 4096, 1) == 4096ull * 4096 / 2);
    static_assert(ShrinkPlan::SkippedBytes(71, 4096, 4096, 2) == 4096ull * 4096 / 2 + 2048ull * 2048 / 2);
    static_assert(ShrinkPlan::SkippedBytes(77, 2048, 1024, 1) == 2048ull * 1024);
    // A whole chain fits; a truncated file does not.
    constexpr auto chain = TextureFormat::ChainBytes(71, 1024, 1024, 0, 11);
    static_assert(ShrinkPlan::Fits(chain, 71, 1024, 1024, 11));
    static_assert(!ShrinkPlan::Fits(chain - 1, 71, 1024, 1024, 11));

    // Archive chunks: a vanilla 4K BC1 texture (13 mips) in four chunks: mip 0, 1, 2, then 3-12.
    using ShrinkPlan::Chunk;
    const auto bytes = [](std::uint32_t first, std::uint32_t count) {
        return static_cast<std::uint32_t>(TextureFormat::ChainBytes(71, 4096, 4096, first, count));
    };
    const auto table = [&] {
        std::array<Chunk, 4> chunks{};
        chunks[0] = { 1000, 10, bytes(0, 1), 0, 0, 0 };
        chunks[1] = { 2000, 10, bytes(1, 1), 1, 1, 0 };
        chunks[2] = { 3000, 10, bytes(2, 1), 2, 2, 0 };
        chunks[3] = { 4000, 10, bytes(3, 10), 3, 12, 0 };
        return chunks;
    };
    {
        auto chunks = table();  // to 1K: whole chunks, nothing skipped
        const auto trim = ShrinkPlan::TrimChunks(chunks.data(), 4, 2, 71, 4096, 4096, 13);
        assert(trim.ok && trim.dropped == 2 && trim.skip == 0);
        assert(chunks[0].offset == 3000 && chunks[0].mipFirst == 0 && chunks[0].mipLast == 0);
        assert(chunks[1].offset == 4000 && chunks[1].mipFirst == 1 && chunks[1].mipLast == 10);
    }
    {
        auto chunks = table();  // to 256: the last chunk straddles, its mip 3 and 4 are skipped
        const auto trim = ShrinkPlan::TrimChunks(chunks.data(), 4, 4, 71, 4096, 4096, 13);
        assert(trim.ok && trim.dropped == 3 && trim.skip == bytes(3, 1) + 0);
        assert(chunks[0].offset == 4000 && chunks[0].mipFirst == 0 && chunks[0].mipLast == 8);
    }
    {
        auto chunks = table();  // 3 levels: chunk 3 starts exactly at the new top
        const auto trim = ShrinkPlan::TrimChunks(chunks.data(), 4, 3, 71, 4096, 4096, 13);
        assert(trim.ok && trim.dropped == 3 && trim.skip == 0 && chunks[0].mipFirst == 0 && chunks[0].mipLast == 9);
    }
    {
        auto chunks = table();  // 5 levels: skip mips 3 and 4
        const auto trim = ShrinkPlan::TrimChunks(chunks.data(), 4, 5, 71, 4096, 4096, 13);
        assert(trim.ok && trim.dropped == 3 && trim.skip == bytes(3, 2));
    }
    {
        auto chunks = table();  // a chunk that does not hold what it says: refused, table untouched
        chunks[2].unpacked += 16;
        const auto before = chunks;
        assert(!ShrinkPlan::TrimChunks(chunks.data(), 4, 2, 71, 4096, 4096, 13).ok);
        assert(chunks[0].offset == before[0].offset && chunks[3].mipLast == before[3].mipLast);
    }
    {
        auto chunks = table();  // a gap in the mips: refused
        chunks[3].mipFirst = 4;
        assert(!ShrinkPlan::TrimChunks(chunks.data(), 4, 2, 71, 4096, 4096, 13).ok);
    }
    {
        std::array<Chunk, 1> one{ Chunk{ 500, 10, bytes(0, 13), 0, 12, 0 } };  // a single chunk: skip inside it
        const auto trim = ShrinkPlan::TrimChunks(one.data(), 1, 2, 71, 4096, 4096, 13);
        assert(trim.ok && trim.dropped == 0 && trim.skip == bytes(0, 2) && one[0].mipFirst == 0 && one[0].mipLast == 10);
    }

    std::printf("ShrinkPlan tests passed\n");
    return 0;
}
