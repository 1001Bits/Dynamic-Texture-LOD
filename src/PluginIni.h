#pragma once

#include <cstdint>
#include <string>

// FO4-only keys in Data/F4SE/Plugins/DynamicTextureLOD.ini that the shared
// core does not parse ([Budget] HostRamFloorMB, SteerToTarget).
namespace PluginIni
{
    std::uint32_t Read(const char* a_section, const char* a_key, std::uint32_t a_fallback);
    // a_fallback when the key is missing.
    std::string ReadString(const char* a_section, const char* a_key, const char* a_fallback);
}
