#include "TextureFeedback.h"
#include "Addresses.h"
#include "GpuGather.h"
#include "GpuFeedback.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <DirectXPackedVector.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <memory>

namespace
{
    constexpr std::size_t kMaxRecords = 32768, kMaxBindings = 65536, kMaxTextures = 16384;
    TextureFeedback::Resolve g_resolve{};
    TextureFeedback::Deliver g_deliver{};
    std::atomic<bool> g_enabled{};
    std::atomic<std::uint64_t> g_dropped{};
    std::uintptr_t g_deviceSlot{};
    // Hooks and renderer resources live for the process. Avoid running the
    // backend destructor later from the loader/CRT thread during shutdown.
    GpuFeedback::Backend* g_backend{};
    std::mutex g_batchLock, g_statsLock;
    TextureFeedback::Stats g_stats;

    // Flat open-addressed epoch hash table: zero per-frame node allocations or frees.
    struct FlatTextureIndexTable
    {
        struct Slot
        {
            std::uint64_t key = 0;
            std::uint64_t generation = 0;
            std::uint32_t index = 0;
            std::uint32_t epoch = 0;
        };
        std::vector<Slot> slots;
        std::uint32_t epoch = 1;

        void Reserve(std::size_t a_pow2Size) { slots.assign(a_pow2Size, Slot{}); }
        void Clear()
        {
            if (++epoch == 0) {
                epoch = 1;
                for (auto& s : slots) s.epoch = 0;
            }
        }
        static std::size_t Hash(std::uint64_t a_key) noexcept
        {
            return static_cast<std::size_t>((a_key ^ (a_key >> 33)) * 0xff51afd7ed558ccdULL);
        }
        std::uint32_t FindOrInsert(const GpuFeedback::Identity& a_id, std::vector<GpuFeedback::Identity>& a_textures)
        {
            const std::size_t mask = slots.size() - 1;
            std::size_t pos = Hash(a_id.key) & mask;
            for (;;) {
                auto& s = slots[pos];
                if (s.epoch != epoch) {
                    const auto idx = static_cast<std::uint32_t>(a_textures.size());
                    a_textures.push_back(a_id);
                    s = Slot{ a_id.key, a_id.generation, idx, epoch };
                    return idx;
                }
                if (s.key == a_id.key) {
                    if (s.generation != a_id.generation || s.index >= a_textures.size() || a_textures[s.index] != a_id) {
                        const auto idx = static_cast<std::uint32_t>(a_textures.size());
                        a_textures.push_back(a_id);
                        s.generation = a_id.generation;
                        s.index = idx;
                    }
                    return s.index;
                }
                pos = (pos + 1) & mask;
            }
        }
    };

    struct FlatMaterialSlotTable
    {
        struct Slot
        {
            std::uint64_t key = 0;
            std::uint32_t value = 0;
            std::uint32_t epoch = 0;
        };
        std::vector<Slot> slots;
        std::uint32_t epoch = 1;

        void Reserve(std::size_t a_pow2Size) { slots.assign(a_pow2Size, Slot{}); }
        void Clear()
        {
            if (++epoch == 0) {
                epoch = 1;
                for (auto& s : slots) s.epoch = 0;
            }
        }
        static std::size_t Hash(std::uint64_t a_key) noexcept
        {
            return static_cast<std::size_t>((a_key ^ (a_key >> 33)) * 0xff51afd7ed558ccdULL);
        }
        std::optional<std::uint32_t> Find(std::uint64_t a_key) const noexcept
        {
            if (slots.empty()) return std::nullopt;
            const std::size_t mask = slots.size() - 1;
            std::size_t pos = Hash(a_key) & mask;
            for (;;) {
                const auto& s = slots[pos];
                if (s.epoch != epoch) return std::nullopt;
                if (s.key == a_key) return s.value;
                pos = (pos + 1) & mask;
            }
        }
        void Insert(std::uint64_t a_key, std::uint32_t a_value) noexcept
        {
            const std::size_t mask = slots.size() - 1;
            std::size_t pos = Hash(a_key) & mask;
            for (;;) {
                auto& s = slots[pos];
                if (s.epoch != epoch || s.key == a_key) {
                    s = Slot{ a_key, a_value, epoch };
                    return;
                }
                pos = (pos + 1) & mask;
            }
        }
    };

    struct Storage
    {
        std::vector<GpuFeedback::Record> records;
        std::vector<GpuFeedback::Binding> bindings;
        std::vector<GpuFeedback::Identity> textures;
        FlatTextureIndexTable indices;
        // Deduplicate material slots per frame by (shaderProperty, packedUV) so repeated draws
        // sharing a shader property reuse one slot instead of re-enumerating textures and bindings.
        FlatMaterialSlotTable materialSlots;
        std::uint32_t materials{};
        void Reserve()
        {
            records.reserve(kMaxRecords);
            bindings.reserve(kMaxBindings);
            textures.reserve(kMaxTextures);
            indices.Reserve(kMaxTextures * 2);      // 32768 slots (>=2x kMaxTextures -> <=50% load factor)
            materialSlots.Reserve(32768);           // 32768 slots (>=2x 16384 max materials -> <=50% load factor)
        }
        void Clear()
        {
            records.clear();
            bindings.clear();
            textures.clear();
            indices.Clear();
            materialSlots.Clear();
            materials = 0;
        }
    } g_collect, g_submit;

    float SanitizeUv(float a_value)
    {
        if (!std::isfinite(a_value)) return 1.0f;
        const float mag = std::fabs(a_value);
        if (!(mag > 0.0f)) return 1.0f;
        return std::clamp(mag, 1.0f / 16.0f, 64.0f);
    }

    bool ValidVec3(const std::array<float, 3>& a_v, bool a_nonNegative = false)
    {
        for (const float c : a_v) {
            if (!std::isfinite(c) || std::fabs(c) > 1e12f) return false;
            if (a_nonNegative && c < 0.0f) return false;
        }
        return true;
    }

    struct Visitor
    {
        const std::uintptr_t* table{};
        std::array<GpuFeedback::Identity, 32> textures{};
        std::size_t count{};
        bool overflow{};
    };

    void IgnoreDestructor(Visitor*) {}
    std::int32_t Visit(Visitor* visitor, RE::NiTexture* owner)
    {
        if (!owner) return 1;
        const auto* texture = owner->rendererTexture;
        if (!texture) return 1;
        std::uint64_t generation{};
        if (!g_resolve(texture, generation)) return 1;
        const GpuFeedback::Identity identity{ reinterpret_cast<std::uint64_t>(texture), generation };
        const auto end = visitor->textures.begin() + visitor->count;
        if (std::find(visitor->textures.begin(), end, identity) != end) return 1;
        if (visitor->count == visitor->textures.size()) { visitor->overflow = true; return 0; }
        visitor->textures[visitor->count++] = identity;
        return 1;
    }

    void Gather(const GpuGather::Draw& draw)
    {
        if (!g_enabled.load(std::memory_order_relaxed) || !draw.shaderProperty || !draw.eyeCount) return;
        if (draw.eyeCount > draw.eyes.size()) { ++g_dropped; return; }
        if (!ValidVec3(draw.worldBounds.center) || !ValidVec3(draw.worldBounds.halfExtent, true)) { ++g_dropped; return; }
        std::array<float, 2> viewScales{};
        for (std::uint32_t eye = 0; eye < draw.eyeCount; ++eye) {
            if (!ValidVec3(draw.eyes[eye].position)) { ++g_dropped; return; }
            const auto& frustum = draw.eyes[eye].frustum;
            const auto scale = GpuBounds::PerspectiveViewScale(frustum[0], frustum[1], frustum[2], frustum[3]);
            if (draw.eyes[eye].orthographic || !scale || !std::isfinite(*scale) || !(*scale > 0.0f) || *scale > 1e6f) {
                ++g_dropped;
                return;
            }
            viewScales[eye] = *scale;
        }

        float u = 1.0f, v = 1.0f;
        if (draw.material) {
            if (REL::Module::IsVR()) {
                const auto* uv = reinterpret_cast<const RE::NiPoint2*>(static_cast<const std::byte*>(draw.material) + 0x14);
                u = SanitizeUv(uv->x);
                v = SanitizeUv(uv->y);
            } else {
                const auto* material = static_cast<const RE::BSShaderMaterial*>(draw.material);
                u = std::min(SanitizeUv(material->texCoordScale[0].x), SanitizeUv(material->texCoordScale[1].x));
                v = std::min(SanitizeUv(material->texCoordScale[0].y), SanitizeUv(material->texCoordScale[1].y));
            }
        }
        const auto packed = static_cast<std::uint32_t>(DirectX::PackedVector::XMConvertFloatToHalf(u)) |
            (static_cast<std::uint32_t>(DirectX::PackedVector::XMConvertFloatToHalf(v)) << 16);
        const std::uint64_t matKey = (reinterpret_cast<std::uintptr_t>(draw.shaderProperty) * 0x9E3779B97F4A7C15ull) ^ packed;

        // Fast path: if this (shaderProperty, UV) already has a material slot this frame, skip ForEachTexture.
        {
            std::scoped_lock lock(g_batchLock);
            if (const auto found = g_collect.materialSlots.Find(matKey)) {
                if (g_collect.records.size() + draw.eyeCount > kMaxRecords) { ++g_dropped; return; }
                for (std::uint32_t eye = 0; eye < draw.eyeCount; ++eye) {
                    GpuFeedback::Record record;
                    record.center = draw.worldBounds.center;
                    record.halfExtents = draw.worldBounds.halfExtent;
                    record.camera = draw.eyes[eye].position;
                    record.materialSlot = *found;
                    record.flags = GpuFeedback::MaterialVisible;
                    record.viewScale = viewScales[eye];
                    g_collect.records.push_back(record);
                }
                return;
            }
        }

        // Verified ForEachTexture ABI: Visit is vslot1, continue iff >=1.
        static const std::uintptr_t table[]{ reinterpret_cast<std::uintptr_t>(&IgnoreDestructor),
                                             reinterpret_cast<std::uintptr_t>(&Visit) };
        Visitor visitor;
        visitor.table = table;
        const auto* propertyTable = *static_cast<const std::uintptr_t* const*>(draw.shaderProperty);
        using Enumerate = std::int32_t (*)(void*, Visitor*);
        reinterpret_cast<Enumerate>(propertyTable[Addr::ForEachTextureSlot()])(draw.shaderProperty, &visitor);
        if (!visitor.count) return;
        if (visitor.overflow) { ++g_dropped; return; }

        std::scoped_lock lock(g_batchLock);
        if (const auto found = g_collect.materialSlots.Find(matKey)) {
            if (g_collect.records.size() + draw.eyeCount > kMaxRecords) { ++g_dropped; return; }
            for (std::uint32_t eye = 0; eye < draw.eyeCount; ++eye) {
                GpuFeedback::Record record;
                record.center = draw.worldBounds.center;
                record.halfExtents = draw.worldBounds.halfExtent;
                record.camera = draw.eyes[eye].position;
                record.materialSlot = *found;
                record.flags = GpuFeedback::MaterialVisible;
                record.viewScale = viewScales[eye];
                g_collect.records.push_back(record);
            }
            return;
        }
        if (g_collect.records.size() + draw.eyeCount > kMaxRecords ||
            g_collect.bindings.size() + visitor.count * 2 > kMaxBindings ||
            g_collect.textures.size() + visitor.count > kMaxTextures || g_collect.materials == 16384) {
            ++g_dropped;
            return;
        }
        try {
            const auto material = g_collect.materials++;
            g_collect.materialSlots.Insert(matKey, material);
            for (std::size_t i = 0; i < visitor.count; ++i) {
                const auto identity = visitor.textures[i];
                const auto texIndex = g_collect.indices.FindOrInsert(identity, g_collect.textures);
                // Until semantic slots are classified, combine direct and UV
                // demand. Lookup/projected textures cannot lose detail here.
                g_collect.bindings.push_back({ material, texIndex, packed, 0 });
                g_collect.bindings.push_back({ material, texIndex, packed, 1 });
            }
            for (std::uint32_t eye = 0; eye < draw.eyeCount; ++eye) {
                GpuFeedback::Record record;
                record.center = draw.worldBounds.center;
                record.halfExtents = draw.worldBounds.halfExtent;
                record.camera = draw.eyes[eye].position;
                record.materialSlot = material;
                record.flags = GpuFeedback::MaterialVisible;
                record.viewScale = viewScales[eye];
                g_collect.records.push_back(record);
            }
        } catch (...) {
            g_collect.Clear(); // never submit partially constructed identities
            ++g_dropped;
        }
    }
}

namespace TextureFeedback
{
    bool Install(bool enabled, Resolve resolve, Deliver deliver)
    {
        if (!enabled) return false;
        if (!resolve || !deliver) return false;
        g_deviceSlot = Addr::Resolve(Addr::D3DDevice);
        if (!g_deviceSlot) return false;
        try { g_collect.Reserve(); g_submit.Reserve(); }
        catch (...) { return false; }
        g_resolve = resolve;
        g_deliver = deliver;
        g_enabled.store(true, std::memory_order_release);
        logger::info("Experimental GPU texture feedback installed: true static AABBs, verified main-view draws, "
            "actual eye positions and per-eye projection scale; additive demand, conservative slot UV, no HiZ claim");
        return true;
    }

    void Observe(const GpuGather::Draw& draw) { Gather(draw); }

    void OnFrame(std::uint64_t frame) noexcept
    {
        if (!g_enabled.load(std::memory_order_relaxed)) return;
        try {
            {
                std::scoped_lock lock(g_batchLock);
                std::swap(g_collect, g_submit);
            }
            // Menu/video presentation can use a different thread from actual
            // world rendering. Establish context ownership only after the
            // verified draw path has supplied its first nonempty batch.
            if (!g_backend && g_submit.records.empty()) return;
            if (!g_backend) {
                auto* device = *reinterpret_cast<ID3D11Device**>(g_deviceSlot);
                if (!device) { g_submit.Clear(); return; }
                Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
                device->GetImmediateContext(&context);
                auto backend = std::make_unique<GpuFeedback::Backend>();
                GpuFeedback::Options options;
                options.maxRecords = kMaxRecords;
                options.maxBindings = kMaxBindings;
                options.maxTextures = kMaxTextures;
                options.maxMeshes = 1;
                if (!backend->Initialize(device, context.Get(), options)) {
                    logger::error("GPU feedback disabled: {}", backend->LastError());
                    g_submit.Clear();
                    g_enabled.store(false);
                    return;
                }
                g_backend = backend.release();
            }
            std::uint64_t delivered{};
            std::uint64_t invalidResults{};
            for (const auto& result : g_backend->Poll(frame)) {
                if (!result.valid) {
                    ++invalidResults;
                    static std::atomic<std::uint32_t> invalidWarned{ 0 };
                    if (invalidWarned.fetch_add(1, std::memory_order_relaxed) < 3)
                        logger::warn("GPU feedback frame {} discarded: {} invalid conversions",
                            result.sourceFrame, result.invalidConversions);
                    continue;
                }
                for (const auto& demand : result.textures) {
                    g_deliver(demand.identity.key, demand.identity.generation, demand.decoded, result.sourceFrame);
                    ++delivered;
                }
            }
            if (!g_submit.records.empty() && g_backend->Ready()) {
                const GpuFeedback::Batch batch{ g_submit.records, g_submit.bindings, g_submit.textures, {}, g_submit.materials };
                g_backend->Submit(batch, frame);
            }
            g_submit.Clear();
            const bool ready = g_backend->Ready();
            if (!ready) g_enabled.store(false, std::memory_order_release);
            const auto stats = g_backend->Statistics();
            std::scoped_lock lock(g_statsLock);
            if (stats.failures > g_stats.failures && g_stats.failures < 3)
                logger::warn("GPU feedback operation failed: {}", g_backend->LastError());
            g_stats.submitted = stats.submitted;
            g_stats.completed = stats.completed;
            g_stats.expired = stats.expired;
            g_stats.rejected = stats.rejected + stats.ringFull + invalidResults;
            g_stats.failures = stats.failures;
            g_stats.bytes = stats.allocatedBytes;
            g_stats.delivered += delivered;
            g_stats.ready = ready;
        } catch (...) {
            g_enabled.store(false, std::memory_order_release);
            std::scoped_lock lock(g_statsLock);
            ++g_stats.failures;
        }
    }

    Stats Statistics()
    {
        std::scoped_lock lock(g_statsLock);
        auto result = g_stats;
        result.enabled = g_enabled.load();
        result.droppedDraws = g_dropped.load();
        return result;
    }
}
