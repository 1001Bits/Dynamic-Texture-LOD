#pragma once

#include <cstdint>
#include <string_view>

// Textures created smaller, as Skyrim's Texture Downscaler does it (owner, 2026-11-19): see ShrinkPlan.h.
// Loose files: the header the game builds from the DDS file is shrunk and its data read from past the dropped
// mips, at creation and whenever the game reads the file again to raise the texture. Archive textures: the
// request's copy of the index entry is made a smaller texture's, so the dropped mips are never even read.
namespace TextureShrink
{
    // Sentinel returned by Rules to mark a texture (UI, sky, gradient) as kept whole so
    // load-time upgrade capping also leaves it untouched even if never visited by the update stage.
    constexpr std::uint32_t kKeepWhole = ~0u;

    // The levels the size rules take off a texture of this size and format; its path when known, empty otherwise
    // (then never more than its path would take). 0 for none, kKeepWhole to keep whole across upgrades too.
    using Rules = std::uint32_t (*)(std::uint32_t a_width, std::uint32_t a_height, std::uint8_t a_format,
        std::string_view a_path);

    // Hooks texture creation and reads. Only during plugin startup, before game worker threads run.
    bool Install(Rules a_rules);

    // Enable or disable lossless collapsing of single solid-color textures to 4x4 (default on).
    void SetCollapseSolid(bool a_enabled);

    // FO4 Texture Downscaler (Nexus 112069, OG/NG/AE) caps texture sizes as they load through the same resource-manager
    // slots and loose-file loader calls. While it is loaded and switched on, it does the fixed cap and this plugin
    // leaves it alone: its own size limit then applies after loading, and the two never stack. After kPostLoad only.
    bool OtherSizeCapActive();

    // A texture object was just created inside CreateStreamingTexture: publish any
    // pending archive shrink/keep-whole state before initial reads or upgrades run.
    void OnBirth(const void* a_texture);

    // A texture object retired or reused: forget what was taken off it.
    void Forget(const void* a_texture);

    // Levels taken off a texture when it was created; 0 for one created at its file's size.
    std::uint32_t LevelsTaken(const void* a_texture);

    // True when Rules marked this texture kKeepWhole (UI, sky, gradient) at creation.
    bool IsKeptWhole(const void* a_texture);

    // Lock-free hints and lookup for multi-chunk archive textures detected as uniform solid color at mip 0.
    bool HasUniform();
    std::uint32_t UniformGeneration();
    std::uint32_t UniformLevel(const void* a_texture);

    struct Stats
    {
        std::uint64_t shrunk = 0;        // textures created smaller
        std::uint64_t rereads = 0;       // whole-file re-reads shifted past the dropped mips
        std::uint64_t bytesSaved = 0;    // mip bytes never uploaded at creation
        std::uint64_t refused = 0;       // wanted smaller, but the file or format did not allow it
        std::uint64_t archives = 0;      // of shrunk, from archives (the rest loose files)
        std::uint64_t straddles = 0;     // archive textures whose first kept chunk also holds dropped mips
        std::uint64_t solidCollapsed = 0;  // solid-color textures collapsed to 4x4 or max degrade
        std::uint64_t solidBytesSaved = 0; // estimated mip bytes saved by solid-color collapsing
    };
    Stats Read();
}
