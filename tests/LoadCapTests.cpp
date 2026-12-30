#include "../src/LoadCap.h"

#include <cassert>
#include <cstdio>

int main()
{
    using dtl::cap::Limits;

    // The MCM size limit: every kind at 1024.
    Limits oneK;
    oneK.edge.fill(1024);
    assert(LoadCap::MostGenerousEdge(oneK) == 1024);
    assert(LoadCap::SizeOnlyLevels(oneK, 71, 4096, 4096) == 2);
    assert(LoadCap::SizeOnlyLevels(oneK, 71, 4096, 2048) == 2);  // the longer edge decides
    assert(LoadCap::SizeOnlyLevels(oneK, 71, 1024, 1024) == 0);
    assert(LoadCap::SizeOnlyLevels(oneK, 71, 512, 512) == 0);

    // A stricter kind cannot be applied before the name is known: the most generous one decides.
    Limits kinds = oneK;
    kinds.edge[static_cast<std::size_t>(dtl::cap::Kind::Normal)] = 512;
    kinds.edge[static_cast<std::size_t>(dtl::cap::Kind::Diffuse)] = 2048;
    assert(LoadCap::MostGenerousEdge(kinds) == 2048);
    assert(LoadCap::SizeOnlyLevels(kinds, 71, 4096, 4096) == 1);

    // A kind or a path rule that keeps full size leaves nothing to cap by size.
    Limits fullKind = oneK;
    fullKind.edge[static_cast<std::size_t>(dtl::cap::Kind::Glow)] = 0;
    assert(LoadCap::MostGenerousEdge(fullKind) == 0);
    assert(LoadCap::SizeOnlyLevels(fullKind, 71, 8192, 8192) == 0);
    Limits fullRule = oneK;
    fullRule.rules.push_back(*dtl::cap::ParseRule("\\actors\\character\\", 0));
    assert(LoadCap::SizeOnlyLevels(fullRule, 71, 8192, 8192) == 0);
    Limits largerRule = oneK;
    largerRule.rules.push_back(*dtl::cap::ParseRule("\\landscape\\", 4096));
    assert(LoadCap::SizeOnlyLevels(largerRule, 71, 8192, 8192) == 1);

    // Mip skip by format needs no name.
    Limits skip;
    skip.skip.levels[static_cast<std::size_t>(dtl::cap::Format::BC1)] = 1;
    skip.skip.minDimension = 1024;
    assert(LoadCap::SizeOnlyLevels(skip, 71, 4096, 4096) == 1);
    assert(LoadCap::SizeOnlyLevels(skip, 83, 4096, 4096) == 0);  // BC5 normal maps keep theirs

    // No limit at all.
    assert(LoadCap::SizeOnlyLevels(Limits{}, 71, 8192, 8192) == 0);

    // A texture created smaller: its cap comes from the file's size, less what creation took. From the smaller size
    // a mip skip would be taken a second time (4096 created as 2048, then held at 1024).
    {
        const std::uint32_t taken = LoadCap::SizeOnlyLevels(skip, 71, 4096, 4096);  // 1, at creation
        const std::uint32_t width = 4096u >> taken, height = 4096u >> taken;
        assert(LoadCap::SizeOnlyLevels(skip, 71, width, height) == 1);  // the mistake: one more
        assert(LoadCap::Remaining(LoadCap::SizeOnlyLevels(skip, 71, width << taken, height << taken), taken) == 0);
        assert(LoadCap::Remaining(dtl::cap::CapLevels(skip, "textures\\a_d.dds", 71, width << taken, height << taken), taken) == 0);
    }
    // Creation could not take everything (a block-compressed side that would not stay a multiple of 4): the rest
    // is taken after loading.
    assert(LoadCap::Remaining(LoadCap::SizeOnlyLevels(oneK, 71, 4096, 4096), 1) == 1);
    // The limit was raised after the texture was created smaller: nothing more to take, and nothing comes back.
    static_assert(LoadCap::Remaining(1, 2) == 0);
    static_assert(LoadCap::Remaining(0, 0) == 0 && LoadCap::Remaining(3, 0) == 3);

    // Upgrades: requested level, current level, floor.
    static_assert(LoadCap::Decide(0, 3, 0).level == 0 && !LoadCap::Decide(0, 3, 0).skip);  // no cap
    static_assert(LoadCap::Decide(2, 3, 1).level == 2 && !LoadCap::Decide(2, 3, 1).skip);  // already within the cap
    static_assert(LoadCap::Decide(0, 3, 2).level == 2 && !LoadCap::Decide(0, 3, 2).skip);  // raised as far as the cap
    static_assert(LoadCap::Decide(0, 2, 2).skip);                                           // at the cap: nothing to load
    static_assert(LoadCap::Decide(0, 1, 2).skip);                                           // above the cap: nothing to load
    static_assert(LoadCap::Decide(1, 2, 2).skip);

    std::printf("LoadCap tests passed\n");
    return 0;
}
