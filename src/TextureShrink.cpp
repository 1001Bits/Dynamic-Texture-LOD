#include "TextureShrink.h"
#include "Addresses.h"
#include "ShrinkPlan.h"
#include "UniformColor.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <array>
#include <atomic>
#include <cstring>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

// Read from the Combined project, 2026-11-19: OG 1.10.163 (PDB names), NG 1.10.984,
// AE 1.11.240 and VR 1.2.72 run the same code here; only the archive index entry moved 8 bytes in 1.11.

namespace
{
    // BSGraphics::LoadTextureData(Texture*, const void* mipData, std::uint32_t size, std::uint32_t level): creates or
    // raises the texture from mip data that starts at its top mip, leaving the top `level` mips off. Three callers
    // on every runtime: the loose-file creation, the loose-file re-read and the archive read.
    constexpr Addr::Location kLoadTextureData{ 415185, 2277289, 0x1DC0E10 };
    // BSGraphics::CreateLooseDDSTexture(stream, srgb, allowDegrade): reads the whole DDS file, builds the header from
    // it, creates the texture and calls LoadTextureData at level 0.
    constexpr Addr::Location kCreateLoose{ 253448, 2277291, 0x1DC13E0 };
    // BSGraphics::Renderer::LoadUpgradeTextureDataFromStream: reads the whole file again to raise a loose texture
    // and calls LoadTextureData at its target level (+0x3E).
    constexpr Addr::Location kRereadLoose{ 23557, 2277271, 0x1DBFBC0 };
    // BSGraphics::Renderer::ReadStreamingTextureData(Texture*, BSTextureStreamer::Stream&): reads an archive
    // texture's chunks into one buffer and calls LoadTextureData at the first chunk's top mip, at creation and when
    // the texture is raised.
    constexpr Addr::Location kReadArchive{ 1395021, 2277269, 0x1DBF770 };
    // BSShaderResourceManager's vtable: the same ID on OG, NG and AE (in every bin). Slot 26 LoadTexture(NiTexture*)
    // creates loose files through CreateTextureFromStream; slot 27 CreateStreamingTexture(NiTexture*, NativeDesc*,
    // ChunkReadDesc*) creates archive textures through the renderer's CreateStreamingTexture. Both are given the
    // NiTexture, so its path is known while the texture is created.
    constexpr Addr::Location kResourceManagerVtbl{ 187043, 187043, 0x30C1F38 };
    constexpr std::size_t kLoadTextureSlot = 26, kCreateStreamingSlot = 27;
    constexpr Addr::Location kCreateTextureFromStream{ 39969, 2276913, 0x1D91500 };
    constexpr Addr::Location kRendererCreateStreaming{ 917602, 2276914, 0x1D91520 };

    // BSTextureStreamer::NativeDesc<TextureHeader>, the request's copy of the archive index entry: chunk count, the
    // offset of the chunk table (TextureDescHeader::QChunkA) and the texture header.
    struct DescLayout
    {
        std::size_t count, chunkOffset, header;
    };
    constexpr DescLayout kDescBefore111{ 0x0D, 0x0E, 0x10 };  // OG 1.10.163, NG 1.10.984, VR 1.2.72
    constexpr DescLayout kDesc111{ 0x0E, 0x10, 0x18 };        // AE 1.11

    // BSGraphics::TextureHeader, in a texture at +0x28 and in an index entry.
    struct Header
    {
        std::uint16_t height;    // 0
        std::uint16_t width;     // 2
        std::uint8_t  mipCount;  // 4
        std::uint8_t  format;    // 5 DXGI_FORMAT
        std::uint8_t  flags;     // 6 bit 0: cubemap
        std::uint8_t  pad7;
    };
    static_assert(sizeof(Header) == 8);
    constexpr std::size_t kHeaderOffset = 0x28;

    Header& HeaderOf(void* a_texture) { return *reinterpret_cast<Header*>(static_cast<std::byte*>(a_texture) + kHeaderOffset); }

    using LoadTextureData_t = void (*)(void*, const void*, std::uint32_t, std::uint32_t);
    using LoadTexture_t = void (*)(void*, RE::NiTexture*);
    using CreateStreaming_t = void (*)(void*, RE::NiTexture*, void*, void*);
    LoadTextureData_t g_loadTextureData{};
    LoadTexture_t g_loadTexture{};
    CreateStreaming_t g_createStreaming{};
    TextureShrink::Rules g_rules{};
    DescLayout g_desc{ kDescBefore111 };

    struct Taken
    {
        std::uint32_t skip;     // bytes before the new top mip: in a loose file's data, or in an archive texture's first chunk
        bool          archive;
        std::uint8_t  levels;   // mips taken off the file's top
    };
    constexpr std::size_t kShards = 64;
    struct PtrHash
    {
        std::size_t operator()(const void* a_ptr) const noexcept
        {
            auto x = reinterpret_cast<std::uintptr_t>(a_ptr);
            x ^= x >> 33;
            x *= 0xff51afd7ed558ccdULL;
            x ^= x >> 33;
            return static_cast<std::size_t>(x);
        }
    };
    struct alignas(64) TakenShard
    {
        std::shared_mutex lock;
        std::unordered_map<const void*, Taken, PtrHash> taken;
        std::unordered_set<const void*, PtrHash> keptWhole;
        std::unordered_map<const void*, std::uint8_t, PtrHash> uniform;
    };
    std::array<TakenShard, kShards> g_shards;
    std::atomic<std::size_t> g_takenCount{ 0 };
    std::atomic<std::size_t> g_keptWholeCount{ 0 };
    std::atomic<std::size_t> g_uniformCount{ 0 };
    std::atomic<std::uint32_t> g_uniformGen{ 1 };
    // 4096-bit (512-byte) lock-free bloom filter for multi-chunk uniform archive textures:
    // rejects 99.9%+ of normal textures in ~2 ns with zero locks or shard lookups.
    alignas(64) std::array<std::atomic<std::uint64_t>, 64> g_uniformBloom{};
    std::atomic<bool> g_collapseSolid{ true };

    void BloomAdd(const void* a_ptr) noexcept
    {
        const auto h = PtrHash{}(a_ptr);
        const std::size_t b1 = h & 4095u;
        const std::size_t b2 = (h >> 12) & 4095u;
        g_uniformBloom[b1 >> 6].fetch_or(1ull << (b1 & 63u), std::memory_order_release);
        g_uniformBloom[b2 >> 6].fetch_or(1ull << (b2 & 63u), std::memory_order_release);
    }

    bool BloomMayContain(const void* a_ptr) noexcept
    {
        const auto h = PtrHash{}(a_ptr);
        const std::size_t b1 = h & 4095u;
        const std::size_t b2 = (h >> 12) & 4095u;
        return (g_uniformBloom[b1 >> 6].load(std::memory_order_acquire) & (1ull << (b1 & 63u))) != 0 &&
               (g_uniformBloom[b2 >> 6].load(std::memory_order_acquire) & (1ull << (b2 & 63u))) != 0;
    }
    std::atomic<std::uint64_t> g_loose{ 0 }, g_looseBytes{ 0 }, g_rereads{ 0 }, g_archives{ 0 }, g_archiveBytes{ 0 },
        g_straddles{ 0 }, g_refused{ 0 }, g_solidCollapsed{ 0 }, g_solidBytes{ 0 };

    TakenShard& ShardOf(const void* a_texture)
    {
        const auto bits = reinterpret_cast<std::uintptr_t>(a_texture);
        return g_shards[((bits >> 6) ^ (bits >> 16)) & (kShards - 1)];
    }

    struct Shrunk
    {
        std::uint32_t levels = 0;  // 0: left alone
        std::uint32_t skip = 0;
        bool          keepWhole = false;
    };

    // The NiTexture slot 26 is creating on this thread. Loose files are made smaller only for it: never for the
    // texture arrays, which call the same creation directly and need every slice at the array's size.
    thread_local RE::NiTexture* t_loading = nullptr;
    // Pending archive shrink/keep-whole state for the BSGraphics::Texture currently being created inside
    // Hook_CreateStreaming, published synchronously in OnBirth before initial reads or upgrades can race.
    thread_local Shrunk t_streaming{};

    std::string_view NameOf(RE::NiTexture* a_texture)
    {
        const std::string_view name = a_texture->GetName();
        return name;
    }

    void Remember(const void* a_texture, Taken a_taken)
    {
        auto& shard = ShardOf(a_texture);
        std::unique_lock lock(shard.lock);
        if (!shard.keptWhole.empty() && shard.keptWhole.erase(a_texture))
            g_keptWholeCount.fetch_sub(1, std::memory_order_release);
        const auto [it, inserted] = shard.taken.insert_or_assign(a_texture, a_taken);
        if (inserted) g_takenCount.fetch_add(1, std::memory_order_release);
    }

    void RememberKeptWhole(const void* a_texture)
    {
        auto& shard = ShardOf(a_texture);
        std::unique_lock lock(shard.lock);
        if (!shard.taken.empty() && shard.taken.erase(a_texture))
            g_takenCount.fetch_sub(1, std::memory_order_release);
        if (!shard.uniform.empty() && shard.uniform.erase(a_texture))
            g_uniformCount.fetch_sub(1, std::memory_order_release);
        if (shard.keptWhole.insert(a_texture).second)
            g_keptWholeCount.fetch_add(1, std::memory_order_release);
    }

    bool RememberUniform(const void* a_texture, std::uint8_t a_levels)
    {
        auto& shard = ShardOf(a_texture);
        std::unique_lock lock(shard.lock);
        if (!shard.keptWhole.empty() && shard.keptWhole.contains(a_texture)) return false;
        const auto [it, inserted] = shard.uniform.insert_or_assign(a_texture, a_levels);
        if (inserted) g_uniformCount.fetch_add(1, std::memory_order_release);
        BloomAdd(a_texture);
        g_uniformGen.fetch_add(1, std::memory_order_release);
        return inserted;
    }

    // Creation from a loose file: the header is the file's. Made a smaller texture's before it is created.
    void Hook_CreateLoose(void* a_texture, const void* a_data, std::uint32_t a_size, std::uint32_t a_level)
    {
        auto& header = HeaderOf(a_texture);
        const std::uint32_t width = header.width, height = header.height, mips = header.mipCount;
        const auto rawWanted = (header.flags & 1u) || !t_loading ? 0u : g_rules(width, height, header.format, NameOf(t_loading));
        if (rawWanted == TextureShrink::kKeepWhole) {
            RememberKeptWhole(a_texture);
            g_loadTextureData(a_texture, a_data, a_size, a_level);
            return;
        }
        const auto wanted = rawWanted;
        const auto capLevels = ShrinkPlan::Feasible(wanted, width, height, mips, header.format);
        std::uint32_t solidLevels = 0;
        const bool fits = ShrinkPlan::Fits(a_size, header.format, width, height, mips);
        if (fits && g_collapseSolid.load(std::memory_order_relaxed) && !(header.flags & 1u) && t_loading &&
            UniformColor::IsUniformMip0(a_data, a_size, header.format, width, height)) {
            solidLevels = UniformColor::CollapseLevels(width, height, mips, header.format);
        }
        const auto levels = std::max(capLevels, solidLevels);
        if (levels && fits) {
            const auto skip = ShrinkPlan::SkippedBytes(header.format, width, height, levels);
            header.width = static_cast<std::uint16_t>(width >> levels);
            header.height = static_cast<std::uint16_t>(height >> levels);
            header.mipCount = static_cast<std::uint8_t>(mips - levels);
            Remember(a_texture, { static_cast<std::uint32_t>(skip), false, static_cast<std::uint8_t>(levels) });
            g_loose.fetch_add(1, std::memory_order_relaxed);
            g_looseBytes.fetch_add(skip, std::memory_order_relaxed);
            if (solidLevels > capLevels) {
                g_solidCollapsed.fetch_add(1, std::memory_order_relaxed);
                g_solidBytes.fetch_add(skip, std::memory_order_relaxed);
            }
            // The level counts from the file's top mip; the smaller texture starts that many mips lower.
            g_loadTextureData(a_texture, static_cast<const std::byte*>(a_data) + skip,
                a_size - static_cast<std::uint32_t>(skip), a_level > levels ? a_level - levels : 0);
            return;
        }
        if (wanted) g_refused.fetch_add(1, std::memory_order_relaxed);
        g_loadTextureData(a_texture, a_data, a_size, a_level);
    }

    // Mip data that starts at the texture's top mip, from a loose file read again or from archive chunks: past what
    // was taken off. For an archive texture only when the read starts at its first chunk, level 0.
    void Shifted(void* a_texture, const void* a_data, std::uint32_t a_size, std::uint32_t a_level, bool a_archive)
    {
        if (g_takenCount.load(std::memory_order_acquire) != 0) {
            Taken taken{};
            {
                auto& shard = ShardOf(a_texture);
                std::shared_lock lock(shard.lock);
                if (const auto it = shard.taken.find(a_texture); it != shard.taken.end()) taken = it->second;
            }
            if (taken.skip && taken.archive == a_archive && taken.skip < a_size && (!a_archive || a_level == 0)) {
                if (!a_archive) g_rereads.fetch_add(1, std::memory_order_relaxed);
                g_loadTextureData(a_texture, static_cast<const std::byte*>(a_data) + taken.skip, a_size - taken.skip, a_level);
                return;
            }
        }
        g_loadTextureData(a_texture, a_data, a_size, a_level);
    }

    void Hook_RereadLoose(void* a_texture, const void* a_data, std::uint32_t a_size, std::uint32_t a_level)
    {
        Shifted(a_texture, a_data, a_size, a_level, false);
    }

    void Hook_ReadArchive(void* a_texture, const void* a_data, std::uint32_t a_size, std::uint32_t a_level)
    {
        // Fast check for solid-color archive textures when mip 0 is loaded.
        if (a_level == 0 && a_texture && a_data && g_collapseSolid.load(std::memory_order_relaxed)) {
            const auto* rawTex = static_cast<const std::byte*>(a_texture);
            auto& header = HeaderOf(a_texture);
            const std::uint32_t width = header.width, height = header.height, mips = header.mipCount;
            if (!(header.flags & 1u) && width > 4 && height > 4 && mips > 1 && !TextureShrink::IsKeptWhole(a_texture)) {
                // Account for any straddling-chunk skip from an existing size-cap trim before reading mip 0.
                std::uint32_t existingSkip = 0;
                if (g_takenCount.load(std::memory_order_acquire) != 0) {
                    auto& shard = ShardOf(a_texture);
                    std::shared_lock lock(shard.lock);
                    if (const auto it = shard.taken.find(a_texture); it != shard.taken.end() && it->second.archive)
                        existingSkip = it->second.skip;
                }
                const auto* mip0Data = existingSkip < a_size ? static_cast<const std::byte*>(a_data) + existingSkip : nullptr;
                const auto mip0Avail = existingSkip < a_size ? a_size - existingSkip : 0u;
                if (mip0Data && UniformColor::IsUniformMip0(mip0Data, mip0Avail, header.format, width, height)) {
                    const auto solidLevels = UniformColor::CollapseLevels(width, height, mips, header.format);
                    if (solidLevels) {
                        void* resource = nullptr;
                        void* streamData = nullptr;
                        std::memcpy(&resource, rawTex + 0x08, sizeof(resource));
                        std::memcpy(&streamData, rawTex + 0x18, sizeof(streamData));
                        // Single-shot archive creation (not yet on GPU, no streamData): shrink directly to 4x4!
                        if (!resource && !streamData && ShrinkPlan::Fits(mip0Avail, header.format, width, height, mips)) {
                            const auto skip = ShrinkPlan::SkippedBytes(header.format, width, height, solidLevels);
                            header.width = static_cast<std::uint16_t>(width >> solidLevels);
                            header.height = static_cast<std::uint16_t>(height >> solidLevels);
                            header.mipCount = static_cast<std::uint8_t>(mips - solidLevels);
                            g_solidCollapsed.fetch_add(1, std::memory_order_relaxed);
                            g_solidBytes.fetch_add(skip, std::memory_order_relaxed);
                            g_loadTextureData(a_texture, mip0Data + skip,
                                mip0Avail - static_cast<std::uint32_t>(skip), 0);
                            return;
                        }
                        // Multi-chunk streaming archive texture: record so Lod immediately degrades to max native
                        // level (~99.6% VRAM freed) and UpgradeFloor holds it there permanently.
                        if (RememberUniform(a_texture, static_cast<std::uint8_t>(solidLevels))) {
                            const auto nativeDrop = std::min<std::uint32_t>(solidLevels, 4u);
                            g_solidCollapsed.fetch_add(1, std::memory_order_relaxed);
                            g_solidBytes.fetch_add(
                                TextureFormat::ChainBytes(header.format, width, height, 0, nativeDrop),
                                std::memory_order_relaxed);
                        }
                    }
                }
            }
        }
        Shifted(a_texture, a_data, a_size, a_level, true);
    }

    void Hook_LoadTexture(void* a_manager, RE::NiTexture* a_texture)
    {
        struct Scope
        {
            RE::NiTexture* previous;
            explicit Scope(RE::NiTexture* a_t) : previous(t_loading) { t_loading = a_t; }
            ~Scope() { t_loading = previous; }
        } scope(a_texture);
        g_loadTexture(a_manager, a_texture);
    }

    // An archive texture: the request's copy of its index entry, before the renderer reads it. Its header and chunk
    // table become those of a smaller texture, as an archive built smaller would have them: the request then reads,
    // creates and later raises only that. Untouched unless every chunk holds exactly what it says.
    Shrunk ShrinkEntry(void* a_entry, std::string_view a_name)
    {
        auto* entry = static_cast<std::byte*>(a_entry);
        auto& header = *reinterpret_cast<Header*>(entry + g_desc.header);
        auto& count = *reinterpret_cast<std::uint8_t*>(entry + g_desc.count);
        const auto chunkOffset = *reinterpret_cast<const std::uint16_t*>(entry + g_desc.chunkOffset);
        if ((header.flags & 1u) || count == 0 || count > 4 || chunkOffset < g_desc.header + sizeof(Header) ||
            chunkOffset > 0x40)
            return {};
        const std::uint32_t width = header.width, height = header.height, mips = header.mipCount;
        const auto rawWanted = g_rules(width, height, header.format, a_name);
        if (rawWanted == TextureShrink::kKeepWhole) return { 0, 0, true };
        const auto wanted = rawWanted;
        const auto levels = ShrinkPlan::Feasible(wanted, width, height, mips, header.format);
        if (!levels) {
            if (wanted) g_refused.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
        auto* chunks = reinterpret_cast<ShrinkPlan::Chunk*>(entry + chunkOffset);
        const auto trim = ShrinkPlan::TrimChunks(chunks, count, levels, header.format, width, height, mips);
        if (!trim.ok) {
            g_refused.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
        for (std::uint32_t i = count - trim.dropped; i < count; ++i) chunks[i] = ShrinkPlan::Chunk{};
        count = static_cast<std::uint8_t>(count - trim.dropped);
        header.width = static_cast<std::uint16_t>(width >> levels);
        header.height = static_cast<std::uint16_t>(height >> levels);
        header.mipCount = static_cast<std::uint8_t>(mips - levels);
        g_archives.fetch_add(1, std::memory_order_relaxed);
        g_archiveBytes.fetch_add(TextureFormat::ChainBytes(header.format, width, height, 0, levels), std::memory_order_relaxed);
        if (trim.skip) g_straddles.fetch_add(1, std::memory_order_relaxed);
        return { levels, static_cast<std::uint32_t>(trim.skip), false };
    }

    void Hook_CreateStreaming(void* a_manager, RE::NiTexture* a_texture, void* a_entry, void* a_request)
    {
        const auto shrunk = a_texture && a_entry ? ShrinkEntry(a_entry, NameOf(a_texture)) : Shrunk{};
        struct StreamingScope
        {
            Shrunk previous;
            explicit StreamingScope(Shrunk a_next) : previous(t_streaming) { t_streaming = a_next; }
            ~StreamingScope() { t_streaming = previous; }
        } scope(shrunk);
        g_createStreaming(a_manager, a_texture, a_entry, a_request);
        // Idempotent fallback if TextureLifecycle::OnBirth did not consume t_streaming during creation.
        const auto remaining = std::exchange(t_streaming, Shrunk{});
        if (a_texture && a_texture->rendererTexture) {
            if (remaining.keepWhole) RememberKeptWhole(a_texture->rendererTexture);
            else if (remaining.levels)
                Remember(a_texture->rendererTexture, { remaining.skip, true, static_cast<std::uint8_t>(remaining.levels) });
        }
    }

    std::uintptr_t CallTarget(std::uintptr_t a_at)
    {
        std::int32_t displacement{};
        std::memcpy(&displacement, reinterpret_cast<const void*>(a_at + 1), sizeof(displacement));
        return static_cast<std::uintptr_t>(static_cast<std::intptr_t>(a_at + 5) + displacement);
    }

    std::vector<std::uintptr_t> CallsTo(std::uintptr_t a_target)
    {
        const auto text = REL::Module::get().segment(REL::Segment::text);
        std::vector<std::uintptr_t> result;
        for (auto at = text.address(); at + 5 <= text.address() + text.size(); ++at)
            if (*reinterpret_cast<const std::uint8_t*>(at) == 0xE8 && CallTarget(at) == a_target) result.push_back(at);
        return result;
    }

    // The loader's calls, function by function: how far into each one its call sits on every runtime (Combined project,
    // 2026-11-19: OG +0x17E/+0xF5/+0xBC, AE +0x17A/+0xF9/+0x148), with room to spare but short of the next function
    // that calls the loader. Not by the unwind table: it splits these functions into fragments (in game, 2026-12-03).
    constexpr std::size_t kCreateWindow = 0x300, kRereadWindow = 0x180, kReadWindow = 0x200;

    std::vector<std::uintptr_t> Within(const std::vector<std::uintptr_t>& a_sites, std::uintptr_t a_function, std::size_t a_size)
    {
        std::vector<std::uintptr_t> inside;
        for (const auto site : a_sites)
            if (site >= a_function && site < a_function + a_size) inside.push_back(site);
        return inside;
    }

    // Whether a function calls a_target directly within its first a_bytes: the vtable slot holds what it should.
    bool Calls(std::uintptr_t a_function, std::uintptr_t a_target, std::size_t a_bytes)
    {
        const auto text = REL::Module::get().segment(REL::Segment::text);
        if (a_function < text.address() || a_function + a_bytes + 5 > text.address() + text.size()) return false;
        for (auto at = a_function; at < a_function + a_bytes; ++at)
            if (*reinterpret_cast<const std::uint8_t*>(at) == 0xE8 && CallTarget(at) == a_target) return true;
        return false;
    }

    // a_original is stored before the slot leads to the hook: another thread may call through the slot at once.
    template <class T>
    bool PatchSlot(std::uintptr_t a_vtable, std::size_t a_slot, const void* a_hook, T& a_original)
    {
        auto* slot = reinterpret_cast<PVOID volatile*>(a_vtable + a_slot * sizeof(std::uintptr_t));
        DWORD protection{};
        if (!::VirtualProtect(const_cast<PVOID*>(slot), sizeof(*slot), PAGE_READWRITE, &protection)) return false;
        a_original = reinterpret_cast<T>(*slot);
        std::atomic_thread_fence(std::memory_order_release);
        ::InterlockedExchangePointer(slot, const_cast<void*>(a_hook));
        DWORD ignored{};
        ::VirtualProtect(const_cast<PVOID*>(slot), sizeof(*slot), protection, &ignored);
        return true;
    }
}

namespace TextureShrink
{
    bool Install(Rules a_rules)
    {
        const auto load = Addr::Resolve(kLoadTextureData);
        const auto create = Addr::Resolve(kCreateLoose);
        const auto reread = Addr::Resolve(kRereadLoose);
        const auto readArchive = Addr::Resolve(kReadArchive);
        const auto vtable = Addr::Resolve(kResourceManagerVtbl);
        const auto fromStream = Addr::Resolve(kCreateTextureFromStream);
        const auto rendererStreaming = Addr::Resolve(kRendererCreateStreaming);
        if (!a_rules || !load || !create || !reread || !readArchive || !vtable || !fromStream || !rendererStreaming) {
            logger::warn("Smaller textures: no verified addresses for this runtime");
            return false;
        }
        // The loader's three callers: exactly one call in each.
        const auto sites = CallsTo(load);
        const auto inCreates = Within(sites, create, kCreateWindow);
        const auto inRereads = Within(sites, reread, kRereadWindow);
        const auto inReads = Within(sites, readArchive, kReadWindow);
        const auto loadSlot = *reinterpret_cast<const std::uintptr_t*>(vtable + kLoadTextureSlot * sizeof(std::uintptr_t));
        const auto streamSlot = *reinterpret_cast<const std::uintptr_t*>(vtable + kCreateStreamingSlot * sizeof(std::uintptr_t));
        const bool slotsMatch = Calls(loadSlot, fromStream, 0x100) && Calls(streamSlot, rendererStreaming, 0x100);
        if (sites.size() != 3 || inCreates.size() != 1 || inRereads.size() != 1 || inReads.size() != 1 || !slotsMatch) {
            logger::warn("Smaller textures: unexpected code ({} loader calls; {}, {} and {} in creation, re-read and archive "
                         "read; resource manager slots {}); not installed, the size limit applies after loading",
                sites.size(), inCreates.size(), inRereads.size(), inReads.size(), slotsMatch ? "as expected" : "differ");
            return false;
        }
        const auto inCreate = inCreates[0], inReread = inRereads[0], inRead = inReads[0];
        const auto version = REL::Module::get().version();
        g_desc = !REL::Module::IsVR() && version >= REL::Version{ 1, 11, 0, 0 } ? kDesc111 : kDescBefore111;
        g_loadTextureData = reinterpret_cast<LoadTextureData_t>(load);
        g_rules = a_rules;
        std::atomic_thread_fence(std::memory_order_release);
        auto& trampoline = F4SE::GetTrampoline();
        trampoline.write_call<5>(inCreate, Hook_CreateLoose);
        trampoline.write_call<5>(inReread, Hook_RereadLoose);
        trampoline.write_call<5>(inRead, Hook_ReadArchive);
        if (!PatchSlot(vtable, kLoadTextureSlot, reinterpret_cast<const void*>(&Hook_LoadTexture), g_loadTexture)) {
            logger::warn("Smaller textures: resource manager vtable not writable; loose files keep their size");
            return true;  // the call patches only shift data for textures that were taken off, so none: harmless
        }
        const bool archives = PatchSlot(vtable, kCreateStreamingSlot, reinterpret_cast<const void*>(&Hook_CreateStreaming),
            g_createStreaming);
        logger::info("Smaller textures installed: loose files{} ({} index entry layout)",
            archives ? " and archives" : " only, the archive slot is not writable",
            g_desc.header == kDesc111.header ? "1.11" : "1.10");
        return true;
    }

    void SetCollapseSolid(bool a_enabled)
    {
        g_collapseSolid.store(a_enabled, std::memory_order_relaxed);
    }

    bool OtherSizeCapActive()
    {
        if (!::GetModuleHandleW(L"FO4TextureDownscaler.dll")) return false;
        // Its own switch: [Plugin] On=0 leaves every texture at full size and installs nothing.
        std::error_code ec;
        const auto ini = std::filesystem::absolute(L"Data/F4SE/Plugins/FO4TextureDownscaler.ini", ec).wstring();
        return ini.empty() ? true : ::GetPrivateProfileIntW(L"Plugin", L"On", 1, ini.c_str()) != 0;
    }

    void OnBirth(const void* a_texture)
    {
        if (!a_texture || (!t_streaming.keepWhole && !t_streaming.levels)) return;
        const auto pending = std::exchange(t_streaming, Shrunk{});
        if (pending.keepWhole) RememberKeptWhole(a_texture);
        else if (pending.levels)
            Remember(a_texture, { pending.skip, true, static_cast<std::uint8_t>(pending.levels) });
    }

    void Forget(const void* a_texture)
    {
        if (g_takenCount.load(std::memory_order_acquire) == 0 &&
            g_keptWholeCount.load(std::memory_order_acquire) == 0 &&
            g_uniformCount.load(std::memory_order_acquire) == 0)
            return;
        auto& shard = ShardOf(a_texture);
        std::unique_lock lock(shard.lock);
        if (!shard.taken.empty() && shard.taken.erase(a_texture))
            g_takenCount.fetch_sub(1, std::memory_order_release);
        if (!shard.keptWhole.empty() && shard.keptWhole.erase(a_texture))
            g_keptWholeCount.fetch_sub(1, std::memory_order_release);
        if (!shard.uniform.empty() && shard.uniform.erase(a_texture))
            g_uniformCount.fetch_sub(1, std::memory_order_release);
    }

    std::uint32_t LevelsTaken(const void* a_texture)
    {
        if (g_takenCount.load(std::memory_order_acquire) == 0) return 0u;
        auto& shard = ShardOf(a_texture);
        std::shared_lock lock(shard.lock);
        const auto it = shard.taken.find(a_texture);
        return it == shard.taken.end() ? 0u : it->second.levels;
    }

    bool IsKeptWhole(const void* a_texture)
    {
        if (g_keptWholeCount.load(std::memory_order_acquire) == 0) return false;
        auto& shard = ShardOf(a_texture);
        std::shared_lock lock(shard.lock);
        return shard.keptWhole.contains(a_texture);
    }

    bool HasUniform()
    {
        return g_uniformCount.load(std::memory_order_acquire) != 0;
    }

    std::uint32_t UniformGeneration()
    {
        return g_uniformGen.load(std::memory_order_acquire);
    }

    std::uint32_t UniformLevel(const void* a_texture)
    {
        if (g_uniformCount.load(std::memory_order_acquire) == 0 || !BloomMayContain(a_texture)) return 0u;
        auto& shard = ShardOf(a_texture);
        std::shared_lock lock(shard.lock);
        const auto it = shard.uniform.find(a_texture);
        return it == shard.uniform.end() ? 0u : it->second;
    }

    Stats Read()
    {
        return { g_loose.load(std::memory_order_relaxed) + g_archives.load(std::memory_order_relaxed),
            g_rereads.load(std::memory_order_relaxed),
            g_looseBytes.load(std::memory_order_relaxed) + g_archiveBytes.load(std::memory_order_relaxed),
            g_refused.load(std::memory_order_relaxed), g_archives.load(std::memory_order_relaxed),
            g_straddles.load(std::memory_order_relaxed),
            g_solidCollapsed.load(std::memory_order_relaxed),
            g_solidBytes.load(std::memory_order_relaxed) };
    }
}
