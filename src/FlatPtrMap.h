#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace dtl_fo4
{
    inline std::size_t HashPtr(const void* a_ptr) noexcept
    {
        auto x = reinterpret_cast<std::uintptr_t>(a_ptr);
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33;
        return static_cast<std::size_t>(x);
    }

    // Open-addressed linear-probing hash map keyed by non-null const void*,
    // using Knuth Algorithm R backshift-delete so tombstones never accumulate.
    // Eliminates per-node heap allocations and pointer chasing on hot worker paths.
    template <class V>
    class FlatPtrMap
    {
    public:
        struct Slot
        {
            const void* key = nullptr;
            V           value{};
        };

        std::size_t size() const noexcept { return size_; }
        bool        empty() const noexcept { return size_ == 0; }
        std::size_t capacity() const noexcept { return slots_.size(); }

        void clear()
        {
            for (auto& s : slots_) {
                if (s.key) {
                    s.key = nullptr;
                    s.value = V{};
                }
            }
            size_ = 0;
        }

        V* find(const void* a_key) noexcept
        {
            if (!a_key || slots_.empty()) return nullptr;
            const std::size_t mask = slots_.size() - 1;
            std::size_t pos = HashPtr(a_key) & mask;
            for (;;) {
                auto& s = slots_[pos];
                if (s.key == a_key) return &s.value;
                if (!s.key) return nullptr;
                pos = (pos + 1) & mask;
            }
        }

        const V* find(const void* a_key) const noexcept
        {
            if (!a_key || slots_.empty()) return nullptr;
            const std::size_t mask = slots_.size() - 1;
            std::size_t pos = HashPtr(a_key) & mask;
            for (;;) {
                const auto& s = slots_[pos];
                if (s.key == a_key) return &s.value;
                if (!s.key) return nullptr;
                pos = (pos + 1) & mask;
            }
        }

        V& find_or_insert(const void* a_key)
        {
            if (slots_.empty() || (size_ + 1) * 8 > slots_.size() * 5) {
                rehash(slots_.empty() ? 64u : slots_.size() * 2u);
            }
            const std::size_t mask = slots_.size() - 1;
            std::size_t pos = HashPtr(a_key) & mask;
            for (;;) {
                auto& s = slots_[pos];
                if (s.key == a_key) return s.value;
                if (!s.key) {
                    s.key = a_key;
                    s.value = V{};
                    ++size_;
                    return s.value;
                }
                pos = (pos + 1) & mask;
            }
        }

        bool erase(const void* a_key) noexcept
        {
            if (!a_key || slots_.empty()) return false;
            const std::size_t mask = slots_.size() - 1;
            std::size_t pos = HashPtr(a_key) & mask;
            for (;;) {
                const auto* k = slots_[pos].key;
                if (k == a_key) {
                    erase_at(pos);
                    return true;
                }
                if (!k) return false;
                pos = (pos + 1) & mask;
            }
        }

        template <class Fn>
        void for_each(Fn&& a_fn)
        {
            for (auto& s : slots_) {
                if (s.key) a_fn(s.key, s.value);
            }
        }

        template <class Fn>
        void for_each(Fn&& a_fn) const
        {
            for (const auto& s : slots_) {
                if (s.key) a_fn(s.key, s.value);
            }
        }

        // Visits every occupied slot exactly once; erases slots where a_pred(key, value) returns true.
        template <class Pred>
        void erase_if(Pred&& a_pred)
        {
            if (size_ == 0 || slots_.empty()) return;
            const std::size_t cap = slots_.size();
            const std::size_t mask = cap - 1;
            // Start right after an empty slot so backshift-delete never wraps past the start boundary.
            std::size_t start = 0;
            while (start < cap && slots_[start].key != nullptr) ++start;
            if (start == cap) return;  // unreachable while load factor < 1
            for (std::size_t step = 1; step < cap; ++step) {
                const std::size_t idx = (start + step) & mask;
                while (slots_[idx].key != nullptr && a_pred(slots_[idx].key, slots_[idx].value)) {
                    erase_at(idx);
                }
            }
        }

    private:
        void erase_at(std::size_t a_pos) noexcept
        {
            const std::size_t mask = slots_.size() - 1;
            std::size_t hole = a_pos;
            slots_[hole].key = nullptr;
            slots_[hole].value = V{};
            --size_;
            std::size_t curr = (hole + 1) & mask;
            while (slots_[curr].key != nullptr) {
                const std::size_t home = HashPtr(slots_[curr].key) & mask;
                const std::size_t distCurr = (curr - home) & mask;
                const std::size_t distHole = (hole - home) & mask;
                if (distHole < distCurr) {
                    slots_[hole] = std::move(slots_[curr]);
                    slots_[curr].key = nullptr;
                    slots_[curr].value = V{};
                    hole = curr;
                }
                curr = (curr + 1) & mask;
            }
        }

        void rehash(std::size_t a_newCap)
        {
            std::vector<Slot> next(a_newCap);
            const std::size_t mask = a_newCap - 1;
            for (auto& s : slots_) {
                if (!s.key) continue;
                std::size_t pos = HashPtr(s.key) & mask;
                while (next[pos].key != nullptr) pos = (pos + 1) & mask;
                next[pos] = std::move(s);
            }
            slots_ = std::move(next);
        }

        std::vector<Slot> slots_;
        std::size_t       size_ = 0;
    };
}
