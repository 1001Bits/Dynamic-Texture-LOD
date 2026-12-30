# Dynamic Texture LOD (Fallout 4)

F4SE plugin that adjusts texture detail using object demand, material UV tiling and the driver's video memory budget. Version 1.1 development adds Starfield's recovered angular texture policy and staged planner; the original pixel policy remains available.

**Development build; full streaming equivalence is still being implemented.** The [runtime report](docs/RUNTIME-BENCHMARKS.md) records the previous 1.0 tests on Fallout 4 1.10.163 and 1.11.240, including scene-dependent memory reductions and the absence of valid displayed-FPS measurements. Those numbers do not validate version 1.1. New implementation and validation progress is tracked in [the equivalence ledger](docs/STREAMING-EQUIVALENCE.md). Hook locations and instruction boundaries have also been checked against 1.10.984 and VR 1.2.72; static checks are not gameplay validation.

Requires F4SE/F4SEVR and the matching Fallout 4 Address Library. The implementation uses CommonLib and the shared Dynamic Texture LOD Core, with no RoseEden source dependency.

## Behavior

`Policy=1` uses Starfield's angular texture thresholds and staged upgrade, degradation and balancing decisions. Its renderer-frame worker allows 10 ms slices with 100-entry visits and a gather barrier between cycles. The currently enabled Fallout 4 gather still uses a bounding-sphere proxy, material UV banks and a distance-bias fallback of one; exact AABB and GPU gather integration are under development. These approximations prevent a claim of full equivalence.

`Policy=0` retains the original estimate: projected sphere pixels divided by material UV scale, compared with the smaller texture dimension, plus a safety mip. Both policies combine shared textures' maximum observed demand and prioritize nearby objects.

Memory pressure uses three lines below the DXGI budget. With the defaults, the budget line is 128 MiB below it, the target is another 896 MiB lower, and the upgrade ceiling is 65% of the way from target to line. Usage is the larger of DXGI and the game's dedicated GPU memory performance counter. Rising shared GPU memory can also trigger emergency pressure. Normal upgrades are prioritized and limited to a soft 34 MiB slice per planning cycle; the last texture can overshoot the remaining allowance.

At the ceiling, an upgrade can trade detail with less important textures if the estimated savings pay for it. Over the budget line, unseen textures rank first for lowering, then the smallest visible uses, until the estimated overage is covered. Earlier pending changes are included. These are mip-byte estimates, not a guarantee about immediate DXGI usage: the engine streams asynchronously and other resources also consume memory.

The defaults are `Policy=1`, `Unseen=3`, `PressureOnly=1`. With room available, the planner requests no lowering. Unseen objects retain demand based on distance, reducing changes caused by turning the camera. Detail lost under pressure returns through a refill allowance after 30 seconds of calm, while newly required screen detail can return sooner. The quality guard prevents detail above vanilla and protects visible detail outside emergencies. `StarfieldExact=1` restores source policy settings for comparison tests. See [the pressure-first design and current evidence](docs/FO4-V2-PRESSURE-FIRST.md); performance gains remain unverified.

## Settings

`Data/F4SE/Plugins/DynamicTextureLOD.ini` is written with defaults if missing:

```ini
[General]
Enabled=1
LogLevel=2

[LOD]
Policy=1
ScreenSize=1
SafetyMargin=1
NearDistance=875
Unseen=3
PressureOnly=1
StarfieldExact=0
NoLowerRadius=0

[Smoothing]
UnseenDelayMs=3000
DegradeCooldownMs=3000
HysteresisPercent=20
RoomCycleMs=250
RaiseCooldownMs=30000
UpgradeHoldSpeed=600

[Budget]
Enabled=1
Reserve=128
Target=896
UpgradeCeiling=65
OverDebounceFrames=3
CreditPendingFrees=1
AdaptiveSampling=1
RefillGap=1024
RefillCalmMs=30000
ProcessCounters=1
OverflowSharedMB=256
AutoTarget=1
SteerUpgradeLimit=1
DryRun=0
LogTimeline=0

[MaxSize]
Diffuse=0
Normal=0
Specular=0
Glow=0
Other=0

[MaxSizeFolders]

[MipSkip]
BC1=0
BC3=0
BC4=0
BC5=0
BC7=0
Other=0
MinDimension=1024
```

Three additions (2026-10-14) are not yet tested in game; see [the parity note](docs/FO4-SPS-PARITY-2026-10-14.md):
- `AutoTarget` keeps the largest video memory jump measured in play free, as Skyrim Performance Solution recommends its reserve.
- `SteerUpgradeLimit` stops the game's own streamer from raising textures past the budget line while memory is tight.
- `[MaxSize]` and `[MaxSizeFolders]` are optional largest sizes per kind and per folder, as Skyrim's Texture Downscaler sets them. They are off by default because they keep less detail than the game would.

Three more from Fallout 76 (2026-10-24), also untested in game:
- `[MipSkip]` leaves mips off textures by compression format, for example BC1/BC3 diffuse maps but not BC5 normal maps, only above `MinDimension` and never below it. Off by default.
- `NoLowerRadius` keeps the game's own detail on anything this close to the camera, even in an emergency and under size caps. Off by default; Fallout 76 uses 100.
- `UpgradeHoldSpeed` raises nothing while the camera moves faster than this many units per second, as the game holds its own raises above `fTextureUpgradeDisabledMinSpeed` (600). On by default at 600.

- `ScreenSize=0` requests full visible detail, subject to memory pressure.
- `Policy`: 0 selects the legacy pixel policy; 1 selects the Starfield angular planner.
- `SafetyMargin` retains 0–3 extra mip levels in the screen-size estimate and the angular planner's quality guard.
- `NearDistance` is in game units; 875 is approximately 12.5 metres. It gives nearby objects preference, not exemption from emergency lowering. Zero disables it.
- `Unseen`: 0 keeps the last detail, 1 lowers under pressure, 2 always lowers, 3 sizes unseen objects by distance. Emergency decisions can still lower textures with policy 0.
- `PressureOnly=1` prevents lowering while the angular planner has room. `RefillGap` and `RefillCalmMs` control gradual restoration after pressure.
- `StarfieldExact=1` resets the quality guard, smoothing and pressure-first settings to the recovered source policy for comparisons.
- `Reserve` and `Target` are MiB. `UpgradeCeiling` is a percentage between the target and budget line.
- With `Policy=1`, `DryRun=1` logs a hypothetical plan while requesting full detail. Legacy `Policy=0` retains its original dry-run behavior, including screen-size changes. Use `General.Enabled=0` to disable all plugin changes.
- `LogTimeline=1` logs video memory usage and backend activity once per second. With `General.Enabled=0`, only memory diagnostics run; LOD hooks and planning remain disabled.

The old `Headroom` setting is no longer used. The packaged ini contains the current settings and comments. Logs go to the game's F4SE log directory.

## Engine integration

Fallout 4's existing texture streamer performs lowering and restoration. The plugin overrides per-object and per-texture decisions only in the native texture traversal. It wraps the adjacent `ForEachTexture` calls to scope observations to their own object and obtain UV scale from whichever shader property the engine visits.

The active and preceding native traversal rounds determine visibility and maximum texture requirements. Wall-clock expiry would be unsafe because the engine time-slices this work. Explicit engine resets also advance the round. Objects loading through other paths retain native distance decisions except during a budget emergency; forced fast-travel and fixed-level passes remain native.

Desktop camera basis vectors and frustum slopes have been checked in the executable. FO4 VR has a different texture-visitor slot and a smaller material layout with one UV scale; both are handled separately. **VR currently treats all visited objects as visible**, so it forgoes frustum-based unseen savings while retaining screen-size and pressure decisions.

Only textures admitted by the native streamer are considered. Unsupported formats, cubemaps and insufficient mip chains retain native decisions. The currently validated managed reduction is three mip levels. Native allocation/retirement hooks invalidate stale identities, and queued requests are checked against current generation, resource and demand. Request completion and physical memory release are logged separately; neither a suggestion nor a level transition is credited as physical free memory. GPU feedback and mesh streaming are active development workstreams, not established behavior of this build.

See [the takeover audit](docs/TAKEOVER-AUDIT.md) for addresses, evidence, tests and remaining uncertainties.

## Building

Needs Visual Studio 2022, CommonLibF4 (alandtse's multi-runtime fork) in `external/CommonLibF4`, vcpkg in `external/vcpkg`, and the shared core in `external/DynamicTextureLODCore`.

From an x64 Native Tools Command Prompt:

```bat
cmake --preset vs2022-ninja-windows-vcpkg -DDEPLOY_PLUGIN=OFF
cmake --build build -j 2
```

`build/src/DynamicTextureLOD-<version>.7z` contains the DLL and default ini. `DEPLOY_PLUGIN` defaults to ON in the project; the command above disables copying into installed game folders.

Core regression tests can be run from the core project with `cmake -S tests -B build-tests`, `cmake --build build-tests`, and `ctest --test-dir build-tests --output-on-failure`. `tools/verify_fo4_hooks.py` checks hook addresses and call boundaries against local executables without launching the game.
