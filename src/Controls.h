#pragma once

// In-game controls: the mod's live on/off, the texture size limit, where lowering starts, the radius without
// lowering, the exceptions, the performance display and the development keys, from MCM
// (Data/MCM/Settings/DynamicTextureLOD.ini, where MCM saves what the player changed), else the plugin INI
// ([General] TextureLimit, Exceptions, ShowOverlay, DevKeys; [Budget] Target; [LOD] NoLowerRadius), else MCM's
// defaults (Data/MCM/Config/DynamicTextureLOD/settings.ini).
namespace Controls
{
    // Reads the settings now and once a second after, on its own thread.
    void Start();

    // True when a fixed texture size limit (TextureLimit / LowVramMode) is configured in MCM or plugin INI.
    bool HasFixedLimit();

    // MCM "Show performance display": the VRAM bar, off by default, also with the mod off.
    bool ShowOverlay();

    // Render thread, every frame: F11 switches the mod on or off while the development keys are on.
    void OnFrame();
}
