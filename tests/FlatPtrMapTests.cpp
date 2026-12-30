#include "../src/FlatPtrMap.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <memory>
#include <unordered_map>
#include <vector>

struct Payload
{
    std::uint64_t a = 0;
    std::unique_ptr<int> ptr;
};

int main()
{
    dtl_fo4::FlatPtrMap<Payload> map;
    std::unordered_map<const void*, std::uint64_t> ref;

    // 1. Insert 1000 keys (triggers multiple rehashes)
    for (std::uintptr_t i = 1; i <= 1000; ++i) {
        const auto* k = reinterpret_cast<const void*>(i * 64);
        auto& v = map.find_or_insert(k);
        v.a = i * 7;
        v.ptr = std::make_unique<int>(static_cast<int>(i));
        ref[k] = i * 7;
    }
    assert(map.size() == 1000);
    for (const auto& [k, expected] : ref) {
        auto* got = map.find(k);
        assert(got && got->a == expected && got->ptr && *got->ptr == static_cast<int>(expected / 7));
    }

    // 2. Erase every 3rd key and verify backshift integrity
    for (std::uintptr_t i = 1; i <= 1000; i += 3) {
        const auto* k = reinterpret_cast<const void*>(i * 64);
        assert(map.erase(k));
        assert(!map.erase(k));
        ref.erase(k);
    }
    assert(map.size() == ref.size());
    for (std::uintptr_t i = 1; i <= 1000; ++i) {
        const auto* k = reinterpret_cast<const void*>(i * 64);
        auto* got = map.find(k);
        if (ref.contains(k)) {
            assert(got && got->a == ref[k]);
        } else {
            assert(got == nullptr);
        }
    }

    // 3. erase_if: visit every remaining entry exactly once and erase evens
    std::unordered_map<const void*, int> visits;
    map.erase_if([&](const void* k, Payload& v) {
        ++visits[k];
        if ((v.a & 1u) == 0) {
            ref.erase(k);
            return true;
        }
        return false;
    });
    assert(map.size() == ref.size());
    for (const auto& [k, count] : visits) {
        assert(count == 1);
    }
    for (const auto& [k, expected] : ref) {
        auto* got = map.find(k);
        assert(got && got->a == expected);
    }

    // 4. Heavy churn (insert/erase cycles to confirm no tombstone degradation)
    for (std::uintptr_t round = 0; round < 20; ++round) {
        for (std::uintptr_t i = 1; i <= 200; ++i) {
            const auto* k = reinterpret_cast<const void*>((round * 200 + i) * 128);
            map.find_or_insert(k).a = i;
            ref[k] = i;
        }
        for (std::uintptr_t i = 1; i <= 200; ++i) {
            const auto* k = reinterpret_cast<const void*>((round * 200 + i) * 128);
            assert(map.erase(k));
            ref.erase(k);
        }
    }
    assert(map.size() == ref.size());
    for (const auto& [k, expected] : ref) {
        auto* got = map.find(k);
        assert(got && got->a == expected);
    }

    map.clear();
    assert(map.empty() && map.size() == 0);
    std::cout << "FlatPtrMapTests passed!\n";
    return 0;
}
