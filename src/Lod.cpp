#include "Lod.h"

#include "Addresses.h"
#include "FaultReport.h"
#include "FlatPtrMap.h"
#include "FramePump.h"
#include "LoadCap.h"
#include "TextureShrink.h"
#include "TextureLifecycle.h"
#include "RequestDemand.h"
#include "NativeAnswer.h"
#include "ChangeRate.h"
#include "NativeLimits.h"
#include "TextureFeedback.h"
#include "GpuGather.h"
#include "Fo4Mesh.h"
#include "Fo4MeshLifetimeDiagnostics.h"
#include "NativeTextureLevels.h"
#include "PluginIni.h"
#include "Vram.h"
#include "core/BudgetMode.h"
#include "core/Frustum.h"
#include "core/LodPolicy.h"
#include "core/Observation.h"
#include "core/Planner.h"
#include "core/StarfieldPlanner.h"
#include "core/StarfieldPolicy.h"
#include "core/StreamingLedger.h"
#include "core/Settings.h"
#include "core/SpeedHold.h"
#include "core/TextureFormat.h"

#include <cctype>
#include <cstring>
#include <condition_variable>
#include <format>
#include <string>
#include <typeinfo>

namespace
{
    // GetTextureMaxDegradeLevel's answer on every runtime.
    constexpr std::uint32_t kEngineMaxLevel = 3;
    constexpr std::uint32_t kSourceMaxLevel = 4;
    std::uint32_t g_sourceMaxLevel = kEngineMaxLevel;

    constexpr float kDefaultTanHalfFovY = 0.7f;  // about 70 degrees
    constexpr float kDefaultScreenHeight = 1080.0f;

    // ── Tuning ───────────────────────────────────────────────────────────────

    constexpr auto kPlanEvery = std::chrono::milliseconds(100);

    // The engine may take arbitrarily long to finish a texture traversal.
    // Keep observations from the active and last completed round.
    alignas(64) std::atomic<std::uint64_t> g_round{ 1 };
    // Bumped whenever planner state or texture lifecycle invalidates per-thread visit caches.
    alignas(64) std::atomic<std::uint64_t> g_planVersion{ 1 };
    // Bumped when ForgetTexture removes an entry while caps are populated.
    alignas(64) std::atomic<std::uint64_t> g_capRetireGen{ 1 };

    alignas(64) std::atomic<bool> g_installed{ false };
    bool g_meshObservations{}, g_meshInstalled{};
    // Read on every visit; fixed at install from the settings.
    bool g_qualityGuard = false, g_timeline = false, g_exact = false;
    float g_nearDistance = 0.0f;
    // Wider than the view, so the edge of a turn is already counted as seen.
    constexpr float kGuardBand = 1.25f;
    std::atomic<std::uint8_t> g_mode{ static_cast<std::uint8_t>(dtl::Mode::Unlimited) };

    alignas(64) std::atomic<std::uint64_t> g_objectsMeasured{ 0 };
    std::atomic<std::uint64_t> g_texturesAnswered{ 0 };
    // Opt-in diagnostics: transitions between native visits, not a count of
    // every engine streaming operation or proof of plugin-attributed savings.
    std::atomic<std::uint64_t> g_observedLowerings{ 0 };
    std::atomic<std::uint64_t> g_observedRestores{ 0 };
    alignas(64) std::atomic<std::uint64_t> g_frames{ 0 };
    std::atomic<std::uint64_t> g_cycles{ 0 }, g_requests{ 0 };
    std::atomic<std::uint64_t> g_completedRequests{ 0 }, g_cancelledRequests{ 0 };
    std::atomic<std::uint64_t> g_peakPlanMicroseconds{ 0 };
    alignas(64) std::atomic<std::uint64_t> g_births{ 0 }, g_retirements{ 0 };
    std::atomic<std::uint64_t> g_staleDemand{ 0 };
    // Timeline only: the last finished planning cycle.
    std::atomic<std::uint32_t> g_planHeld{ 0 }, g_planAccepted{ 0 }, g_planStale{ 0 };
    std::atomic<std::uint64_t> g_inheritedObservations{ 0 }, g_scopedVisitors{ 0 };
    // Test arms ([Experimental]), fixed at install: 1 does all of this
    // plugin's work but gives the game its own answers, 2 only forwards.
    // A planner failure moves to terminal state 3 (forward-only, never undone).
    constexpr std::uint32_t kFailedSafePassthrough = 3;
    alignas(64) std::atomic<std::uint32_t> g_passthrough{ 0 };
    std::atomic<bool> g_disableInInteriors{ false }, g_inInterior{ false };
    std::uint32_t Passthrough()
    {
        const auto state = g_passthrough.load(std::memory_order_relaxed);
        if (state == kFailedSafePassthrough) return 2u;
        if (state != 2u && g_disableInInteriors.load(std::memory_order_relaxed) &&
            g_inInterior.load(std::memory_order_relaxed))
            return 2u;
        return state;
    }
    // Lod::SetActive: the passthrough configured at load, whether the fail-safe ran (never undone), and a
    // switch-off whose upgrade limit OnFrame still has to hand back.
    std::uint32_t g_configuredPassthrough = 0;
    std::atomic<bool> g_failedSafe{ false }, g_releaseLimit{ false };

    // Pressure first with room to spare: what this plugin did not lower takes
    // the game's own level, as without the plugin. Also before the planner has
    // weighed any reading (unlimited): where no renderer frame ever reaches the
    // frame hook (players with ReShade, 2026-11-03: 0 frames, 0 planner cycles),
    // keeping each texture's current level only let the game lower textures and
    // never raise them again.
    bool FollowsGame(const dtl::Settings& a_settings)
    {
        const auto mode = g_mode.load(std::memory_order_relaxed);
        return a_settings.policy == static_cast<std::uint32_t>(dtl::DetailPolicy::Starfield) && a_settings.pressureOnly &&
            (mode == static_cast<std::uint8_t>(dtl::Mode::Room) || mode == static_cast<std::uint8_t>(dtl::Mode::Unlimited));
    }
    bool g_legacyPending = false;
    // Overflow counters when more than 8 threads hit StageSlot().
    alignas(64) std::atomic<std::uint64_t> g_batchAddsOverflow{ 0 };
    std::atomic<std::uint64_t> g_nearVisitsOverflow{ 0 };
    // When the first object was measured: the world began rendering.
    std::atomic<std::int64_t> g_worldStartMs{ 0 };
    // Coverage, timeline only: each texture the native pass offers, counted
    // once a round by what becomes of it, with its resident bytes. Offered
    // ones reach this plugin's answer; fixed ones the engine keeps at full
    // detail (no allow-degrade flag); unmeasured ones come from passes with
    // no object measurement (decals, detached). Two banks by round parity:
    // the log shows the last finished round.
    enum Coverage : std::uint8_t { kOffered, kNativeFixed, kUnmeasured, kNoRenderer, kCoverageClasses };
    std::array<std::array<std::atomic<std::uint64_t>, kCoverageClasses>, 2> g_coverageTextures{}, g_coverageBytes{};
    const volatile std::uint64_t* g_nativeTextureBytes = nullptr;
    volatile std::uint64_t* g_nativeUpgradeLimit = nullptr;
    // [Budget] SteerUpgradeLimit, SteerToTarget (FO4 only) and [MaxSize]
    // [MipSkip], fixed at install.
    bool g_steerUpgradeLimit = false, g_steerToTarget = false, g_caps = false;
    std::atomic<std::uint64_t> g_upgradeLimitWrites{ 0 };
    // [LOD] NoLowerRadius, live from MCM "No lowering near the player" (0 when off), and the object visits it gave
    // to the game.
    alignas(64) std::atomic<std::uint32_t> g_noLowerRadius{ 0 };
    // MCM "Full detail for hair, grass and thin objects", live: textures whose path holds one of [Exceptions]
    // Paths always take the game's own level (players, 2026-11-03: thin strands thin out or vanish when lowered).
    // The patterns are fixed at install, lowercase with backslashes.
    std::atomic<bool> g_exceptions{ false };
    std::vector<std::string> g_exceptionPatterns;
    constexpr const char* kDefaultExceptions = "\\hair\\,\\grass\\,wire,fence,chainlink,cable,foliage,leaves,leaf,branch";
    // [Smoothing] MaxChangesPerSecond, configured at install. Planner thread only.
    ChangeRate g_changeRate;
    // [Smoothing] UpgradeHoldSpeed: the camera moves too fast for raises.
    // Written by the planner thread, read when requests are accepted.
    std::atomic<bool> g_upgradeHold{ false };
    std::atomic<std::uint64_t> g_upgradeHolds{ 0 };
    // Planner thread only: reused sorted vector of cycle demand snapshots (zero node churn per cycle).
    std::vector<std::pair<std::uint64_t, RequestDemand::Snapshot>> g_cycleDemand;

    // Per-thread timing and hot counters: each worker writes only its own 64-byte cache line.
    struct alignas(64) StageThread
    {
        std::atomic<std::uint32_t> tag{ 0 };
        std::atomic<std::uint64_t> nanoseconds{ 0 }, calls{ 0 };
        std::atomic<std::uint64_t> batchAdds{ 0 }, nearVisits{ 0 };
    };
    std::array<StageThread, 8> g_stageThreads;
    std::atomic<std::uint32_t> g_nextThreadTag{ 1 }, g_presentThread{ 0 }, g_roundThread{ 0 };
    thread_local std::uint32_t t_threadTag = 0;
    thread_local StageThread* t_stageSlot = nullptr;

    std::uint32_t ThreadTag()
    {
        if (t_threadTag == 0) t_threadTag = g_nextThreadTag.fetch_add(1, std::memory_order_relaxed);
        return t_threadTag;
    }

    StageThread* StageSlot()
    {
        if (t_stageSlot) return t_stageSlot;
        const auto tag = ThreadTag();
        for (auto& slot : g_stageThreads) {
            std::uint32_t current = slot.tag.load(std::memory_order_relaxed);
            if (current == 0 && slot.tag.compare_exchange_strong(current, tag)) return t_stageSlot = &slot;
            if (current == tag) return t_stageSlot = &slot;
        }
        return nullptr;
    }

    void RecordBatchAdd() noexcept
    {
        if (auto* slot = StageSlot()) slot->batchAdds.fetch_add(1, std::memory_order_relaxed);
        else g_batchAddsOverflow.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordNearVisit() noexcept
    {
        if (auto* slot = StageSlot()) slot->nearVisits.fetch_add(1, std::memory_order_relaxed);
        else g_nearVisitsOverflow.fetch_add(1, std::memory_order_relaxed);
    }

    std::uint64_t TotalBatchAdds() noexcept
    {
        std::uint64_t total = g_batchAddsOverflow.load(std::memory_order_relaxed);
        for (const auto& slot : g_stageThreads) total += slot.batchAdds.load(std::memory_order_relaxed);
        return total;
    }

    std::uint64_t TotalNearVisits() noexcept
    {
        std::uint64_t total = g_nearVisitsOverflow.load(std::memory_order_relaxed);
        for (const auto& slot : g_stageThreads) total += slot.nearVisits.load(std::memory_order_relaxed);
        return total;
    }

    std::uintptr_t g_screenHeight = 0;  // BSGraphics::State::screenHeight
    using WorldRootCamera_t = RE::NiCamera* (*)();
    WorldRootCamera_t g_worldRootCamera = nullptr;
    dtl::StreamingLedger g_ledger;
    dtl::StarfieldPlanSession g_session;
    std::mutex g_jobLock;
    std::condition_variable g_jobWake, g_jobDone;
    std::uint64_t g_pendingFrame = 0, g_completedFrame = 0;

    // ── Engine layout ────────────────────────────────────────────────────────
    // The same on OG, NG, AE and VR.

    // How the engine describes a texture file.
    struct TextureHeader
    {
        std::uint16_t height;    // 0
        std::uint16_t width;     // 2
        std::uint8_t  mipCount;  // 4
        std::uint8_t  format;    // 5 DXGI_FORMAT
        std::uint8_t  flags;     // 6 bit 0: cubemap
        std::uint8_t  pad7;      // 7
    };
    static_assert(sizeof(TextureHeader) == 0x8);

    constexpr std::uint8_t kHeaderCubemap = 1u << 0;

    // BSGraphics::Texture, only the parts used here.
    struct EngineTexture
    {
        void*         shaderResourceView;  // 00
        void*         resource;            // 08
        std::byte     pad10[0x18];         // 10
        TextureHeader header;              // 28
        std::uint32_t pendingRequests;    // 30 native resource-creator requests
        std::uint32_t refCount;           // 34
        std::byte     pad38[5];           // 38
        std::uint8_t  degradeLevel;        // 3D mips missing from the top now
        std::byte     pad3E;
        std::uint8_t  stateFlags;          // 3F bit0 ready, bit1 deferred operation
    };
    static_assert(offsetof(EngineTexture, header) == 0x28);
    static_assert(offsetof(EngineTexture, degradeLevel) == 0x3D);
    static_assert(offsetof(EngineTexture, stateFlags) == 0x3F);

    // ── Notes, per thread ────────────────────────────────────────────────────

    // The paired per-object calls write and consume this note synchronously.
    // The texture visitor clears it on exit, including the always-rendered
    // pass. Fixed-level passes cannot inherit another object's observation.

    struct Note
    {
        float         pixels = 0.0f;        // the object's size on screen
        float         angular = 0.0f;       // sphere proxy until AABB gather exists
        float         nearest = 0.0f;       // camera to its bounding sphere
        float         screenHeight = 0.0f;
        std::uint32_t vanilla = 0;          // the engine's own level for it
        bool          visible = false;      // in the view frustum
        bool          fresh = false;
        // The visitor's level came from Hook_ObjectLevel's answer, not the
        // engine's: the engine's own is in vanilla. An inherited visit's
        // stand-in is t_inherited instead (NativeLimits::VisitBase).
        bool          direct = false;
        // Within [LOD] NoLowerRadius: the game's own answers, as passthrough.
        bool          near = false;
    };

    thread_local Note t_note;
    // The game's own level for the texture being visited: the plugin never
    // answers with more detail. Set by the functor around each native visit.
    thread_local std::uint32_t t_floor = 0;
    // The game's object level for that visit (NativeLimits::VisitBase), for
    // textures the plugin does not plan; kNoVisitBase outside a Starfield visit.
    constexpr std::uint32_t kNoVisitBase = 0xFFFFFFFFu;
    thread_local std::uint32_t t_visitBase = kNoVisitBase;
    // [MaxSize]: the least detail a size cap leaves the texture being visited,
    // as a level; 0 when none applies. Set by the functor like t_floor.
    thread_local std::uint32_t t_cap = 0;
    thread_local std::uint32_t t_capGeneration = 0;
    // Timeline only: the native visitor's own fields for that visit, before
    // the scoped copy replaced them. A direct visitor's base is this
    // plugin's answer; the floor used the object's own level instead.
    struct VisitDetail
    {
        std::uint8_t base = 0, bias = 0, suppress = 0;
        bool         direct = false;
    };
    thread_local VisitDetail t_visit;

    // The UV tiling of the material whose textures are being visited.
    thread_local float t_uvScale = 1.0f;
    thread_local float t_sourceUv = 1.0f;
    thread_local RE::NiTexture* t_textureOwner = nullptr;
    thread_local bool t_trackedUpdated = false;
    thread_local RE::NiAVObject* t_node = nullptr;
    // Whether this plugin answered the level call of the node being updated or
    // of the nearest enclosing one, and that node's engine level. A room passes
    // its level down to children that make no call of their own; when the level
    // is this plugin's answer, the children take the room's engine level instead
    // (NativeLimits::VisitBase). Saved and restored around each UpdateRec.
    struct Inherited
    {
        bool               ours = false;
        std::uint32_t      vanilla = 0;
        const RE::NiAVObject* node = nullptr;  // whose level call made this record
    };
    thread_local Inherited t_inherited;

    // ── View ─────────────────────────────────────────────────────────────────

    struct View
    {
        RE::NiPoint3 eye;
        RE::NiPoint3 forward;
        RE::NiPoint3 up;
        RE::NiPoint3 right;
        RE::NiFrustum frustum;
        dtl::View    view;
        float        projScale = kDefaultScreenHeight / kDefaultTanHalfFovY;
        float        slLeft = 0.0f, slRight = 0.0f, slBottom = 0.0f, slTop = 0.0f;
        float        rMulLeft = 1.0f, rMulRight = 1.0f, rMulBottom = 1.0f, rMulTop = 1.0f;
        bool         frustumValid = false;
    };

    RE::NiPoint3 CameraAxis(const RE::NiMatrix3& a_matrix, std::size_t a_axis)
    {
        // FO4 stores each basis vector contiguously in a padded NiPoint4.
        // NiCamera::GetWorldDirection reads rotate+00/+04/+08, up +10,
        // right +20. This differs from Skyrim's matrix layout.
        const auto& axis = a_matrix.entry[a_axis];
        return { axis.x, axis.y, axis.z };
    }

    // Read on whatever thread asks, like the engine's own WorldCenter: a value
    // a frame old only moves a borderline texture by one level.
    bool ReadView(View& a_out)
    {
        auto* camera = g_worldRootCamera ? g_worldRootCamera() : nullptr;
        if (!camera) {
            return false;
        }

        // NetImmerse cameras look down their local X axis, with Y up and Z
        // to the right.
        a_out.eye = camera->world.translate;
        a_out.forward = CameraAxis(camera->world.rotate, 0);
        a_out.up = CameraAxis(camera->world.rotate, 1);
        a_out.right = CameraAxis(camera->world.rotate, 2);
        a_out.frustum = camera->viewFrustum;

        const float halfHeight = (a_out.frustum.top - a_out.frustum.bottom) * 0.5f;
        a_out.view.tanHalfFovY = halfHeight > 0.1f && halfHeight < 3.0f ? halfHeight : kDefaultTanHalfFovY;

        const auto height = g_screenHeight ? *reinterpret_cast<const std::uint32_t*>(g_screenHeight) : 0u;
        a_out.view.screenHeight = height >= 240 && height <= 16384 ? static_cast<float>(height) : kDefaultScreenHeight;
        a_out.projScale = a_out.view.screenHeight / a_out.view.tanHalfFovY;

        const float band = g_qualityGuard ? kGuardBand : 1.0f;
        const float sl = a_out.frustum.left * band;
        const float sr = a_out.frustum.right * band;
        const float sb = a_out.frustum.bottom * band;
        const float st = a_out.frustum.top * band;
        a_out.frustumValid = !REL::Module::IsVR() && !a_out.frustum.ortho &&
            std::isfinite(sl) && std::isfinite(sr) && std::isfinite(sb) && std::isfinite(st) &&
            sl < sr && sb < st;
        if (a_out.frustumValid) {
            a_out.slLeft = sl;   a_out.rMulLeft = std::sqrt(1.0f + sl * sl);
            a_out.slRight = sr;  a_out.rMulRight = std::sqrt(1.0f + sr * sr);
            a_out.slBottom = sb; a_out.rMulBottom = std::sqrt(1.0f + sb * sb);
            a_out.slTop = st;    a_out.rMulTop = std::sqrt(1.0f + st * st);
        }
        return true;
    }

    // Last camera position observed on the engine's texture-update thread, so background planner
    // and loader threads never call g_worldRootCamera() concurrently with scene-graph teardown.
    // Published at most once per traversal round so 6 parallel worker threads never contend on it.
    struct PublishedEye
    {
        std::mutex    lock;
        RE::NiPoint3  eye{};
        std::uint64_t atMs = 0;
        bool          valid = false;
    } g_publishedEye;
    std::atomic<std::uint64_t> g_publishedEyeRound{ 0 };

    std::uint64_t SteadyMs();
    std::uint32_t ElapsedMs(std::uint64_t a_now, std::uint64_t a_then);

    void PublishEye(const RE::NiPoint3& a_eye, std::uint64_t a_round)
    {
        if (g_publishedEyeRound.load(std::memory_order_relaxed) == a_round && a_round != 0) return;
        if (g_publishedEyeRound.exchange(a_round, std::memory_order_acq_rel) == a_round && a_round != 0) return;
        const auto nowMs = SteadyMs();
        std::scoped_lock lock(g_publishedEye.lock);
        g_publishedEye.eye = a_eye;
        g_publishedEye.atMs = nowMs;
        g_publishedEye.valid = true;
    }

    bool ReadPublishedEye(RE::NiPoint3& a_eye, std::uint64_t a_nowMs, std::uint64_t a_maxAgeMs)
    {
        std::scoped_lock lock(g_publishedEye.lock);
        if (!g_publishedEye.valid || a_nowMs < g_publishedEye.atMs || a_nowMs - g_publishedEye.atMs > a_maxAgeMs)
            return false;
        a_eye = g_publishedEye.eye;
        return true;
    }

    // Precomputed frustum test (exact equivalent of dtl::SphereInFrustum with 0 sqrt per object).
    bool InViewFast(const View& a_view, float a_dx, float a_dy, float a_dz, float a_radius, float a_nearest) noexcept
    {
        if (!a_view.frustumValid) return true;
        if (g_qualityGuard && g_nearDistance > 0.0f && a_nearest <= g_nearDistance) return true;
        const float depth = a_dx * a_view.forward.x + a_dy * a_view.forward.y + a_dz * a_view.forward.z;
        if (!(depth >= -a_radius)) return !std::isfinite(depth);
        const float across = a_dx * a_view.right.x + a_dy * a_view.right.y + a_dz * a_view.right.z;
        const float rise = a_dx * a_view.up.x + a_dy * a_view.up.y + a_dz * a_view.up.z;
        if (!std::isfinite(across) || !std::isfinite(rise)) return true;
        return across - depth * a_view.slRight <= a_radius * a_view.rMulRight &&
               depth * a_view.slLeft - across <= a_radius * a_view.rMulLeft &&
               rise - depth * a_view.slTop <= a_radius * a_view.rMulTop &&
               depth * a_view.slBottom - rise <= a_radius * a_view.rMulBottom;
    }

    // ── Tracking ─────────────────────────────────────────────────────────────

    constexpr std::uint8_t kNotPlanned = 0xFF;
    constexpr std::uint8_t kNoFloor = 0xFF;

    // One texture, as the update stage has seen it. Hot visit fields packed first for cache locality.
    struct Tracked
    {
        // Hot visit fields (touched on every Hook_TextureLevel visit).
        std::uint16_t width = 0;
        std::uint16_t height = 0;
        std::uint8_t  mips = 0;
        std::uint8_t  format = 0;
        std::uint8_t  lowest = kEngineMaxLevel;  // GetTextureMaxDegradeLevel
        std::uint8_t  current = 0;               // its level at the last visit
        std::uint8_t  cap = 0;                   // [MaxSize] level, never planned below
        std::uint8_t  planned = kNotPlanned;
        bool          held = false;
        bool          nativePending = false;
        bool          nativeNoDegrade = false;
        std::uint8_t  floor[2]{ kNoFloor, kNoFloor };
        std::uint8_t  snapshotLevel = kNotPlanned;
        std::uint32_t capGeneration = 0;         // g_capGeneration that produced cap
        bool          exemptMatches = false;
        bool          emergencyRequest = false;
        std::uint64_t resourceIdentity = 0;
        dtl::StreamingLedger::Ticket ticket = 0;
        std::uint64_t floorRound = 0;
        std::uint64_t nearRound = 0;
        std::uint64_t exemptRound = 0;
        dtl::Observation observation;
        std::uint64_t gpuFrame = 0;
        float         gpuDemand = 0;

        // Cold fields (birth, planner, exceptions, timeline).
        std::uint64_t generation = 0;
        std::uint64_t requestRound = 0;
        std::uint64_t requestMs = 0;
        const char*   exemptName = nullptr;
        RequestDemand::Snapshot requestDemand;
        std::array<std::uint64_t, dtl::kMaxPlanLevel + 1> bytes{};
        // Planner thread only: when it was last seen, last changed level and last came up a level.
        std::uint64_t lastSeenMs = 0, lastChangeMs = 0, lastRaiseMs = 0;

        // Timeline only: why it is where it is, from its last native visit
        // and the planner's last snapshot of it.
        struct Diagnosis
        {
            std::string   name;
            VisitDetail   visit;
            std::uint8_t  objectLevel = 0;  // the object's own level from the engine
            std::uint8_t  visitFloor = 0;
            std::uint8_t  answer = kNotPlanned;  // this plugin's answer to the visit
            std::uint8_t  ownerDesired = 0;
            std::uint8_t  stateFlags = 0;
            std::uint32_t ownerFlags = 0, nativeRequests = 0;
            bool          barrel = false;  // the validated scene's softened barrel, by name
            bool          snapshotted = false, pending = false;
            std::uint8_t  seenCap = kNotPlanned, minLevel = kNotPlanned, rankLevel = kNotPlanned;
            float         pixels = 0.0f, priority = 0.0f;
        };
        std::unique_ptr<Diagnosis> diagnosis;

        void RecordFloor(std::uint64_t a_round, std::uint8_t a_floor)
        {
            if (floorRound != a_round) {
                floor[1] = floorRound + 1 == a_round ? floor[0] : kNoFloor;
                floor[0] = a_floor;
                floorRound = a_round;
            } else {
                floor[0] = std::min(floor[0], a_floor);
            }
        }
        std::uint8_t Floor(std::uint64_t a_round) const
        {
            if (floorRound == 0) return 0;
            const auto d0 = a_round >= floorRound ? a_round - floorRound : 0;
            const auto a = d0 <= 1 ? floor[0] : kNoFloor;
            const auto b = d0 == 0 ? floor[1] : kNoFloor;
            const auto least = std::min(a, b);
            return least == kNoFloor ? 0 : least;
        }
        bool NearOrExempt(std::uint64_t a_round, bool a_radiusOn, bool a_exemptOn) const
        {
            return (a_radiusOn && nearRound != 0 && a_round >= nearRound && a_round - nearRound <= 1) ||
                   (a_exemptOn && exemptRound != 0 && a_round >= exemptRound && a_round - exemptRound <= 1);
        }
    };

    // [MaxSize] [MipSkip]: one NiTexture's cap, kept while its name and file match.
    struct CapMemo
    {
        const void*   renderer = nullptr;  // the texture object the cap was worked out for
        const char*   name = nullptr;  // pooled BSFixedString data
        std::uint16_t width = 0, height = 0;
        std::uint8_t  mips = 0, format = 0, taken = 0, levels = 0;
        std::uint32_t generation = 0;  // g_capGeneration it was worked out for
        std::uint32_t uniformGen = 0;  // TextureShrink::UniformGeneration it was worked out for
    };

    // MCM "Texture size limit", live: every kind of texture at most 2048 (8 GB cards) or 1024 pixels (4 to 6 GB
    // cards) on its longer edge, all the time (the measured below-cap1024 arm: much less video memory, smoother
    // under pressure, visibly softer in places). 0 when off. A smaller [MaxSize] in the INI still wins. Switching
    // re-works every remembered cap. Packed as (generation << 32) | edge so edge and generation never tear.
    std::atomic<std::uint64_t> g_limitState{ 1ull << 32 };

    struct LimitState
    {
        std::uint32_t edge = 0;
        std::uint32_t generation = 1;
    };

    LimitState LoadLimitState()
    {
        const auto packed = g_limitState.load(std::memory_order_acquire);
        return { static_cast<std::uint32_t>(packed & 0xFFFFFFFFu), static_cast<std::uint32_t>(packed >> 32) };
    }

    struct CapResult
    {
        std::uint32_t levels = 0;
        std::uint32_t generation = 0;
    };

    dtl::cap::Limits LimitsFor(std::uint32_t a_edge)
    {
        auto result = dtl::GetSettings().maxSize;
        for (auto& edge : result.edge) edge = edge ? std::min(edge, a_edge) : a_edge;
        return result;
    }

    const dtl::cap::Limits& TextureLimits(std::uint32_t a_edge)
    {
        static const auto twoK = LimitsFor(2048), oneK = LimitsFor(1024), halfK = LimitsFor(512);
        return a_edge == 2048 ? twoK : a_edge == 1024 ? oneK : halfK;
    }
    constexpr std::size_t kCapMemosPerShard = 8192;
    constexpr std::size_t kShards = 64;

    // Fast Murmur3-style pointer mixer (replaces MSVC STL's 8-byte FNV-1a loop on every hot probe).
    struct PtrHash
    {
        std::size_t operator()(const void* a_ptr) const noexcept { return dtl_fo4::HashPtr(a_ptr); }
    };

    // Shards, cache-line-aligned so 6 parallel worker threads and the planner never false-share locks.
    struct alignas(64) Shard
    {
        std::mutex                                          lock;
        dtl_fo4::FlatPtrMap<Tracked>                        textures;
        // Timeline only: the round each visited texture was last counted in.
        std::unordered_map<const void*, std::uint64_t, PtrHash> coverage;
        // [MaxSize] only, keyed by rendererTexture (erased on ForgetTexture).
        dtl_fo4::FlatPtrMap<CapMemo>                        caps;
    };

    std::array<Shard, kShards> g_shards;
    std::atomic<std::uint64_t> g_generation{ 1 };  // 0 is no identity (GpuFeedback rejects it)

    // Per-thread direct-mapped L1 caches: eliminate shard mutex locks and hash probes on repeated
    // same-round visits and repeated [MaxSize]/[MipSkip] lookups.
    constexpr std::size_t kTlsCapCacheSize = 1024;
    struct TlsCapSlot
    {
        const void*   renderer = nullptr;
        const char*   name = nullptr;
        std::uint64_t headerBits = 0;
        std::uint64_t retireGen = 0;
        std::uint32_t generation = 0;
        std::uint8_t  levels = 0;
    };

    constexpr std::size_t kTlsVisitCacheSize = 1024;
    struct TlsVisitSlot
    {
        const void*   texture = nullptr;
        std::uint64_t round = 0;
        std::uint64_t planVersion = 0;
        std::uint64_t headerBits = 0;
        std::uint64_t resourceIdentity = 0;
        const char*   exemptName = nullptr;
        float         maxReachPixels = -1.0f;
        float         maxReachPriority = -1.0f;
        float         maxSeenPixels = -1.0f;
        float         maxSeenPriority = -1.0f;
        std::uint32_t capGeneration = 0;
        std::uint8_t  minFloor = kNoFloor;
        std::uint8_t  lowest = 0;
        std::uint8_t  current = 0;
        std::uint8_t  cap = 0;
        std::uint8_t  planned = kNotPlanned;
        bool          held = false;
        bool          nativePending = false;
        bool          nativeNoDegrade = false;
        bool          seen = false;
        bool          near = false;
        bool          exempt = false;
        bool          exemptMatches = false;
    };

    constexpr std::size_t kTlsPostCacheSize = 512;
    struct TlsPostSlot
    {
        const void*   renderer = nullptr;
        std::uint64_t round = 0;
        std::uint64_t planVersion = 0;
        bool          noDegrade = false;
        bool          pending = false;
    };
    struct WorkerTlsCaches
    {
        std::array<TlsCapSlot, kTlsCapCacheSize>     caps{};
        std::array<TlsVisitSlot, kTlsVisitCacheSize> visits{};
        std::array<TlsPostSlot, kTlsPostCacheSize>   posts{};
    };

    // Lazily heap-allocated per actual texture worker thread so static .tls stays tiny (8 bytes)
    // and never wastes memory on Fallout 4's ~50 non-worker threads or hits Windows TLS limits.
    thread_local std::unique_ptr<WorkerTlsCaches> t_workerCaches;

    WorkerTlsCaches& TlsCaches()
    {
        auto* p = t_workerCaches.get();
        if (!p) [[unlikely]] {
            t_workerCaches = std::make_unique<WorkerTlsCaches>();
            p = t_workerCaches.get();
        }
        return *p;
    }

    std::uint64_t PackHeader(const TextureHeader& a_header) noexcept
    {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &a_header, sizeof(bits));
        return bits;
    }

    std::size_t ShardIndex(const void* a_texture) noexcept
    {
        const auto bits = reinterpret_cast<std::uintptr_t>(a_texture);
        return ((bits >> 6) ^ (bits >> 16)) & (kShards - 1);
    }

    Shard& ShardOf(const void* a_texture)
    {
        return g_shards[ShardIndex(a_texture)];
    }

    bool FeedbackIdentity(const void* texture, std::uint64_t& generation)
    {
        auto& shard = ShardOf(texture);
        std::scoped_lock lock(shard.lock);
        const auto* tracked = shard.textures.find(texture);
        if (!tracked || !tracked->resourceIdentity) return false;
        generation = tracked->generation;
        return true;
    }

    void FeedbackDemand(std::uint64_t key, std::uint64_t generation, float demand, std::uint64_t frame)
    {
        if (!std::isfinite(demand) || demand < 0) return;
        const auto* texture = reinterpret_cast<const void*>(key);
        auto& shard = ShardOf(texture);
        std::scoped_lock lock(shard.lock);
        auto* tracked = shard.textures.find(texture);
        if (!tracked || tracked->generation != generation || tracked->gpuFrame > frame) return;
        tracked->gpuDemand = demand;
        tracked->gpuFrame = frame;
        g_planVersion.fetch_add(1, std::memory_order_release);
    }

    void ForgetTexture(void* texture)
    {
        auto& shard = ShardOf(texture);
        std::scoped_lock lock(shard.lock);
        if (!shard.caps.empty() && shard.caps.erase(texture)) {
            g_capRetireGen.fetch_add(1, std::memory_order_release);
        }
        if (g_timeline) shard.coverage.erase(texture);
        auto* tracked = shard.textures.find(texture);
        if (!tracked) return;
        if (tracked->ticket) g_ledger.CancelChange(tracked->ticket,
            { reinterpret_cast<std::uint64_t>(texture), tracked->generation });
        shard.textures.erase(texture);
        g_planVersion.fetch_add(1, std::memory_order_release);
    }

    void OnTextureBirth(void* texture)
    {
        // The header has not been initialized yet. Remove stale ownership
        // without touching it; publish any pending archive shrink/keep-whole
        // state before initial reads or upgrades can race.
        ForgetTexture(texture);
        TextureShrink::Forget(texture);
        TextureShrink::OnBirth(texture);
        g_births.fetch_add(1, std::memory_order_relaxed);
    }

    void OnTextureRetire(void* texture)
    {
        ForgetTexture(texture);
        TextureShrink::Forget(texture);
        g_retirements.fetch_add(1, std::memory_order_relaxed);
    }

    // Kept whole by the size limit: menus, the sky and the effects' colour gradients. The texture update stage
    // rarely visits them, and they should never be capped on creation, visit, or upgrade.
    bool KeptWhole(std::string_view a_path)
    {
        for (const std::string_view folder : { R"(interface\)", R"(sky\)", R"(effects\gradients\)" }) {
            if (a_path.starts_with(folder)) return true;
            for (auto at = a_path.find(folder); at != std::string_view::npos; at = a_path.find(folder, at + 1))
                if (at > 0 && a_path[at - 1] == '\\') return true;
        }
        return false;
    }

    // Stack-buffered case/slash normalization to avoid heap allocation on hot texture paths.
    template <class Fn>
    auto WithNormalizedPath(std::string_view a_raw, Fn&& a_fn)
    {
        char stack[512];
        if (a_raw.size() <= sizeof(stack)) {
            for (std::size_t i = 0; i < a_raw.size(); ++i) {
                const unsigned char c = static_cast<unsigned char>(a_raw[i]);
                stack[i] = c == '/' ? '\\' : static_cast<char>(std::tolower(c));
            }
            return a_fn(std::string_view(stack, a_raw.size()));
        }
        std::string heap(a_raw);
        for (char& ch : heap) {
            const unsigned char c = static_cast<unsigned char>(ch);
            ch = c == '/' ? '\\' : static_cast<char>(std::tolower(c));
        }
        return a_fn(std::string_view(heap));
    }

    bool MatchesException(std::string_view a_name)
    {
        if (a_name.empty() || g_exceptionPatterns.empty()) return false;
        return WithNormalizedPath(a_name, [](std::string_view a_path) {
            return std::ranges::any_of(g_exceptionPatterns,
                [a_path](const std::string& pattern) { return a_path.find(pattern) != std::string_view::npos; });
        });
    }

    // [MaxSize] [MipSkip]: the level that brings this texture within its size
    // limits, never more than the game itself can take off it; 0 when none
    // applies. Matched by path once per texture, then remembered by name and file.
    CapResult CapFor(RE::NiTexture* a_owner)
    {
        const auto state = LoadLimitState();
        const bool sizeCapsOn = g_caps || state.edge != 0;
        const bool hasUniform = TextureShrink::HasUniform();
        if (!(sizeCapsOn || hasUniform) || Passthrough() != 0 || !a_owner || !a_owner->rendererTexture)
            return { 0u, state.generation };
        const void* renderer = a_owner->rendererTexture;
        const auto& header = reinterpret_cast<const EngineTexture*>(renderer)->header;
        if ((header.flags & kHeaderCubemap) || header.width == 0 || header.height == 0 || header.mipCount <= 1 ||
            !TextureFormat::IsSupported(header.format)) return { 0u, state.generation };
        // Lock-free bloom fast path when no size limit is active: rejects 99.9%+ of normal textures
        // in ~2 ns without touching shard.caps or TLS cap slots.
        if (!sizeCapsOn) {
            const auto uni = TextureShrink::UniformLevel(renderer);
            if (!uni) return { 0u, state.generation };
            const auto uniMost = NativeTextureLevels::Maximum(header.width, header.height, header.mipCount,
                std::min(uni, g_sourceMaxLevel), TextureFormat::IsBlockCompressed(header.format));
            return { uniMost, state.generation };
        }
        const std::string_view name = a_owner->GetName();
        const auto headerBits = PackHeader(header);
        const auto uniformGen = hasUniform ? TextureShrink::UniformGeneration() : 0u;
        const auto retireGen = g_capRetireGen.load(std::memory_order_acquire) ^
            (static_cast<std::uint64_t>(uniformGen) << 32);
        auto& tlsSlot = TlsCaches().caps[dtl_fo4::HashPtr(renderer) & (kTlsCapCacheSize - 1)];
        if (tlsSlot.renderer == renderer && tlsSlot.generation == state.generation &&
            tlsSlot.retireGen == retireGen && tlsSlot.name == name.data() && tlsSlot.headerBits == headerBits) {
            return { tlsSlot.levels, state.generation };
        }
        // Check shard.caps BEFORE querying TextureShrink::LevelsTaken: LevelsTaken is immutable
        // for a texture's lifetime and ForgetTexture erases shard.caps[renderer] on birth/retire.
        {
            auto& shard = ShardOf(renderer);
            std::scoped_lock lock(shard.lock);
            if (const auto* memo = shard.caps.find(renderer)) {
                if (memo->generation == state.generation && memo->uniformGen == uniformGen &&
                    memo->renderer == renderer && memo->name == name.data() &&
                    memo->width == header.width && memo->height == header.height &&
                    memo->mips == header.mipCount && memo->format == header.format) {
                    tlsSlot = { renderer, name.data(), headerBits, retireGen, state.generation, memo->levels };
                    return { memo->levels, state.generation };
                }
            }
        }
        const bool isBc = TextureFormat::IsBlockCompressed(header.format);
        std::uint8_t taken = 0;
        std::uint32_t clamped = 0;
        if (g_caps || state.edge) {
            taken = static_cast<std::uint8_t>(TextureShrink::LevelsTaken(renderer));
            // Compute outside the shard lock so normalization/rule matching never blocks other threads.
            const auto levels = WithNormalizedPath(name, [&](std::string_view a_path) -> std::uint32_t {
                if (KeptWhole(a_path)) return 0u;
                return LoadCap::Remaining(dtl::cap::CapLevels(
                    state.edge ? TextureLimits(state.edge) : dtl::GetSettings().maxSize, a_path, header.format,
                    std::uint32_t{ header.width } << taken, std::uint32_t{ header.height } << taken), taken);
            });
            const auto most = NativeTextureLevels::Maximum(header.width, header.height, header.mipCount, kEngineMaxLevel, isBc);
            clamped = std::min(levels, most);
        }
        if (hasUniform) {
            if (const auto uni = TextureShrink::UniformLevel(renderer)) {
                const auto uniMost = NativeTextureLevels::Maximum(header.width, header.height, header.mipCount,
                    std::min(uni, g_sourceMaxLevel), isBc);
                clamped = std::max(clamped, uniMost);
            }
        }
        const auto clampedByte = static_cast<std::uint8_t>(clamped);
        auto& shard = ShardOf(renderer);
        std::scoped_lock lock(shard.lock);
        if (shard.caps.size() >= kCapMemosPerShard && !shard.caps.find(renderer)) shard.caps.clear();
        shard.caps.find_or_insert(renderer) = { renderer, name.data(), header.width, header.height, header.mipCount,
            header.format, taken, clampedByte, state.generation, uniformGen };
        tlsSlot = { renderer, name.data(), headerBits,
            g_capRetireGen.load(std::memory_order_acquire) ^ (static_cast<std::uint64_t>(uniformGen) << 32),
            state.generation, clampedByte };
        return { clampedByte, state.generation };
    }

    // ── Load-time cap ─────────────────────────────────────────────
    // The size limit applies when the game raises a texture, not only after it: see LoadCap.h. Before a visit has
    // seen a texture its name is unknown, so its size decides, never more strictly than its name would; once seen,
    // the cap its name gives decides, near the camera and for the exceptions too, as it does after loading.

    using TextureUpgrade_t = bool (*)(void*, void*, std::uint32_t, bool, void**);
    using StreamingTextureUpgrade_t = bool (*)(void*, void*, std::uint32_t, bool, void**, void*, void*);
    TextureUpgrade_t g_textureUpgrade = nullptr;
    StreamingTextureUpgrade_t g_streamingTextureUpgrade = nullptr;
    std::atomic<bool> g_loadCapOn{ false };
    std::atomic<std::uint64_t> g_loadCapLowered{ 0 }, g_loadCapSkipped{ 0 }, g_loadCapBytes{ 0 };

    std::uint32_t UpgradeFloor(const void* a_texture)
    {
        const auto state = LoadLimitState();
        const bool hasUniform = TextureShrink::HasUniform();
        if (!g_loadCapOn.load(std::memory_order_relaxed) || !(g_caps || state.edge || hasUniform) ||
            Passthrough() != 0 || !a_texture)
            return 0;
        if (TextureShrink::IsKeptWhole(a_texture)) return 0;
        const auto& header = static_cast<const EngineTexture*>(a_texture)->header;
        if ((header.flags & kHeaderCubemap) || header.width == 0 || header.height == 0 || header.mipCount <= 1 ||
            !TextureFormat::IsSupported(header.format)) return 0;
        const bool isBc = TextureFormat::IsBlockCompressed(header.format);
        std::uint32_t floor = 0;
        if (hasUniform) {
            if (const auto uni = TextureShrink::UniformLevel(a_texture)) {
                floor = NativeTextureLevels::Maximum(header.width, header.height, header.mipCount,
                    std::min(uni, g_sourceMaxLevel), isBc);
            }
        }
        if (!(g_caps || state.edge)) return floor;
        {
            auto& shard = ShardOf(a_texture);
            std::scoped_lock lock(shard.lock);
            if (const auto* tracked = shard.textures.find(a_texture); tracked &&
                tracked->capGeneration == state.generation &&
                tracked->width == header.width && tracked->height == header.height &&
                tracked->mips == header.mipCount && tracked->format == header.format)
                return std::max<std::uint32_t>(tracked->cap, floor);
        }
        const auto& limits = state.edge ? TextureLimits(state.edge) : dtl::GetSettings().maxSize;
        const auto taken = TextureShrink::LevelsTaken(a_texture);
        const auto sizeFloor = std::min(LoadCap::Remaining(LoadCap::SizeOnlyLevels(limits, header.format,
                            std::uint32_t{ header.width } << taken, std::uint32_t{ header.height } << taken), taken),
            NativeTextureLevels::Maximum(header.width, header.height, header.mipCount, kEngineMaxLevel, isBc));
        return std::max(sizeFloor, floor);
    }

    // The level an upgrade of this texture may load, and whether there is nothing to load.
    LoadCap::Upgrade CappedUpgrade(const void* a_texture, std::uint32_t a_level)
    {
        const auto floor = UpgradeFloor(a_texture);
        if (!floor) return { a_level, false };
        const auto& texture = *static_cast<const EngineTexture*>(a_texture);
        const auto& header = texture.header;
        const auto upgrade = LoadCap::Decide(a_level, texture.degradeLevel, floor);
        if (upgrade.skip || upgrade.level != a_level) {
            (upgrade.skip ? g_loadCapSkipped : g_loadCapLowered).fetch_add(1, std::memory_order_relaxed);
            const auto kept = std::min<std::uint32_t>(upgrade.level, header.mipCount);
            if (a_level < kept)
                g_loadCapBytes.fetch_add(TextureFormat::ChainBytes(header.format, header.width, header.height, a_level,
                    kept - a_level), std::memory_order_relaxed);
        }
        return upgrade;
    }

    // Loose files: sets the target the whole-file read loads. Refused, the callers clear the pending request.
    bool Hook_TextureUpgrade(void* a_renderer, void* a_texture, std::uint32_t a_level, bool a_flag, void** a_out)
    {
        const auto upgrade = CappedUpgrade(a_texture, a_level);
        if (upgrade.skip) {
            *a_out = a_texture;
            return false;
        }
        return g_textureUpgrade(a_renderer, a_texture, upgrade.level, a_flag, a_out);
    }

    // Archive textures: the chunks between the level and the current one are read.
    bool Hook_StreamingTextureUpgrade(void* a_renderer, void* a_texture, std::uint32_t a_level, bool a_flag,
        void** a_out, void* a_chunks, void* a_request)
    {
        const auto upgrade = CappedUpgrade(a_texture, a_level);
        if (upgrade.skip) {
            *a_out = a_texture;
            return false;
        }
        return g_streamingTextureUpgrade(a_renderer, a_texture, upgrade.level, a_flag, a_out, a_chunks, a_request);
    }

    std::uint32_t ShrinkRules(std::uint32_t a_width, std::uint32_t a_height, std::uint8_t a_format, std::string_view a_path)
    {
        if (!a_path.empty()) {
            const bool keep = WithNormalizedPath(a_path, [](std::string_view a_norm) { return KeptWhole(a_norm); });
            if (keep) return TextureShrink::kKeepWhole;
        }
        const auto limitEdge = LoadLimitState().edge;
        if (!(g_caps || limitEdge) || Passthrough() != 0) return 0;
        const auto& limits = limitEdge ? TextureLimits(limitEdge) : dtl::GetSettings().maxSize;
        if (a_path.empty()) return LoadCap::SizeOnlyLevels(limits, a_format, a_width, a_height);
        // Fast path: when no mip-skip applies and the texture already fits every configured edge, skip rule scan.
        if (!limits.skip.Any() && limits.rules.empty()) {
            std::uint32_t smallest = 0;
            for (const auto e : limits.edge)
                if (e && (!smallest || e < smallest)) smallest = e;
            if (!smallest || std::max(a_width, a_height) <= smallest) return 0;
        }
        return WithNormalizedPath(a_path, [&](std::string_view a_norm) {
            return dtl::cap::CapLevels(limits, a_norm, a_format, a_width, a_height);
        });
    }

    void LogLoadCap()
    {
        // The summary runs on the timeline thread and, at saves and loads, on the main thread.
        static std::mutex lock;
        std::scoped_lock guard(lock);
        static TextureShrink::Stats shrinkReported{};
        if (const auto shrink = TextureShrink::Read(); shrink.shrunk != shrinkReported.shrunk ||
            shrink.refused != shrinkReported.refused || shrink.rereads != shrinkReported.rereads ||
            shrink.solidCollapsed != shrinkReported.solidCollapsed) {
            shrinkReported = shrink;
            logger::info("[lod-shrink] textures created smaller: {} ({} from archives, {} with a split chunk), {} MB of "
                         "mips never loaded, {} re-reads shifted, {} left as they are (format or file); "
                         "solid-color collapsed: {} ({} MB saved)", shrink.shrunk,
                shrink.archives, shrink.straddles, shrink.bytesSaved >> 20, shrink.rereads, shrink.refused,
                shrink.solidCollapsed, shrink.solidBytesSaved >> 20);
        }
        if (!g_loadCapOn.load(std::memory_order_relaxed)) return;
        static std::uint64_t reported = ~0ull;
        const auto lowered = g_loadCapLowered.load(std::memory_order_relaxed);
        const auto skipped = g_loadCapSkipped.load(std::memory_order_relaxed);
        if (lowered + skipped == reported) return;
        reported = lowered + skipped;
        logger::info("[lod-load] upgrades held at the size limit: {} loaded less, {} not loaded, {} MB never loaded",
            lowered, skipped, g_loadCapBytes.load(std::memory_order_relaxed) >> 20);
    }

    std::uint32_t WantedNow(std::uint32_t a_size, float a_pixels, float a_priority, std::uint32_t a_lowest)
    {
        const auto& settings = dtl::GetSettings();
        if (!settings.screenSize) {
            return 0;
        }
        if (settings.policy == static_cast<std::uint32_t>(dtl::DetailPolicy::Starfield)) {
            return dtl::StarfieldWantedLevel(a_priority, static_cast<std::uint8_t>(a_lowest), settings.sourceTextureThresholds);
        }
        const dtl::Policy policy{ settings.safetyMargin, a_lowest };
        return dtl::WantedLevel(policy, a_size, a_pixels, a_priority >= 2.0f);
    }

    RequestDemand::Snapshot DemandNow(const Tracked& tracked, std::uint64_t round)
    {
        const bool byDistance = dtl::GetSettings().unseen == static_cast<std::uint32_t>(dtl::Unseen::ByDistance);
        return RequestDemand::Capture(tracked.observation, round, byDistance,
            [&tracked](float pixels, float priority) {
                return WantedNow(std::min(tracked.width, tracked.height), pixels, priority, tracked.lowest);
            });
    }

    // ── GetDesiredDegradeLevel ───────────────────────────────────────────────

    using GetDesiredDegradeLevel_t = std::uint32_t (*)(const RE::NiPoint3*, float);
    GetDesiredDegradeLevel_t g_getDesiredDegradeLevel = nullptr;

    // While the player is high-speed loading (fast travel), the engine answers
    // 2 for everything, whatever the distance, so loads finish sooner. Asked
    // about a sphere that reaches everything, it otherwise answers 0, which
    // tells the two apart without reading the player's flags.
    constexpr float kReachesEverything = 1.0e30f;

    bool EngineForcesLevel(const RE::NiPoint3* a_center)
    {
        return g_getDesiredDegradeLevel(a_center, kReachesEverything) != 0;
    }

    // The answer doesn't depend on the object, and fast travel lasts seconds:
    // asked once per native round instead of once per object. Packed into one
    // atomic (round << 1 | forced) so concurrent callers cannot tear round vs flag.
    std::atomic<std::uint64_t> g_forcedState{ 0 };
    bool EngineForcesLevelThisRound(const RE::NiPoint3* a_center)
    {
        const auto round = g_round.load(std::memory_order_relaxed);
        const auto state = g_forcedState.load(std::memory_order_acquire);
        if ((state >> 1) == round && round != 0) return (state & 1ull) != 0;
        const bool forced = EngineForcesLevel(a_center);
        g_forcedState.store((round << 1) | (forced ? 1ull : 0ull), std::memory_order_release);
        // High-speed loading: video memory reads emptier than it is until
        // the scene has streamed in, so refill waits for calm after it.
        if (forced) dtl::budget::NoteLoad();
        return forced;
    }

    // Cached camera view for the duration of one outermost UpdateRec call (~80 us),
    // eliminating ~90%+ of g_worldRootCamera() calls and frustum recomputations.
    thread_local View t_cachedView{};
    thread_local bool t_hasCachedView = false;
    thread_local std::uint32_t t_recDepth = 0;

    // Measures the object whose textures are about to be walked. Direct when
    // the engine called for its level and gets this plugin's answer back;
    // not when a room passed its own level down to it.
    std::uint32_t MeasureObject(const RE::NiPoint3* a_center, float a_radius, bool a_direct)
    {
        const auto policy = dtl::GetSettings().policy;
        const bool needVanilla = a_direct || g_timeline || policy != 1;
        const auto vanilla = needVanilla ? g_getDesiredDegradeLevel(a_center, a_radius) : 0u;
        // What the engine gets for a direct call is what this node's children inherit.
        // Outside UpdateRec (t_node == nullptr, e.g. UpdateAlwaysRender), clear t_inherited so it cannot leak.
        if (a_direct) t_inherited = t_node ? Inherited{ false, vanilla, t_node } : Inherited{};

        if (!a_center || EngineForcesLevelThisRound(a_center)) {
            t_note.fresh = false;
            return vanilla;
        }
        const View* viewPtr = nullptr;
        View localView;
        if (t_recDepth > 0) {
            if (!t_hasCachedView) {
                if (!ReadView(t_cachedView)) {
                    t_note.fresh = false;
                    return vanilla;
                }
                t_hasCachedView = true;
            }
            viewPtr = &t_cachedView;
        } else {
            if (!ReadView(localView)) {
                t_note.fresh = false;
                return vanilla;
            }
            viewPtr = &localView;
        }
        const View& view = *viewPtr;
        const auto roundNow = g_round.load(std::memory_order_relaxed);
        if (g_publishedEyeRound.load(std::memory_order_relaxed) != roundNow)
            PublishEye(view.eye, roundNow);

        const float dx = a_center->x - view.eye.x;
        const float dy = a_center->y - view.eye.y;
        const float dz = a_center->z - view.eye.z;
        const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (!(a_radius > 0.0f) || !std::isfinite(a_radius) || !std::isfinite(distance)) {
            t_note.fresh = false;
            return vanilla;
        }
        const float nearest = std::max(distance - a_radius, dtl::kNearDistance);
        t_note.pixels = a_radius * view.projScale / nearest;
        t_note.angular = dtl::StarfieldAngularSize(a_radius, distance);
        t_note.nearest = dtl::NearestDistance(distance, a_radius);
        t_note.screenHeight = view.view.screenHeight;
        t_note.vanilla = vanilla;
        t_note.visible = InViewFast(view, dx, dy, dz, a_radius, t_note.nearest);
        t_note.fresh = true;
        t_note.direct = a_direct;
        t_note.near = t_note.nearest < static_cast<float>(g_noLowerRadius.load(std::memory_order_relaxed));
        if (t_note.near) RecordNearVisit();
        if (g_timeline) g_objectsMeasured.fetch_add(1, std::memory_order_relaxed);
        if (g_worldStartMs.load(std::memory_order_relaxed) == 0) {
            std::int64_t none = 0;
            g_worldStartMs.compare_exchange_strong(none, std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        }

        // The texture's own answer is the smaller one, so it decides.
        if (Passthrough() == 1 || t_note.near) return vanilla;
        if (a_direct && t_node) t_inherited = { true, vanilla, t_node };
        return policy == 1 ? g_sourceMaxLevel : kEngineMaxLevel;
    }

    std::uint32_t Hook_ObjectLevel(const RE::NiPoint3* a_center, float a_radius)
    {
        if (Passthrough() == 2) return g_getDesiredDegradeLevel(a_center, a_radius);
        return MeasureObject(a_center, a_radius, true);
    }

    // Everything else: objects loading in, the bounds of a room, decals. Over
    // the budget line, what loads now comes in at the lowest level, and the
    // planner brings it back once there is room.
    std::uint32_t Hook_OtherLevel(const RE::NiPoint3* a_center, float a_radius)
    {
        t_note.fresh = false;
        const auto vanilla = g_getDesiredDegradeLevel(a_center, a_radius);
        // The game's level for a node without a direct call of its own; the
        // record of the node's own direct call stays (see below). Outside
        // UpdateRec (t_node == nullptr), always clear t_inherited so a prior
        // Mode::Over call cannot leak into later unmeasured functor visits.
        if (!t_node) t_inherited = {};
        else if (t_inherited.node != t_node) t_inherited = { false, vanilla, t_node };
        if (Passthrough()) return vanilla;
        const bool over = !dtl::GetSettings().dryRun &&
            g_mode.load(std::memory_order_relaxed) == static_cast<std::uint8_t>(dtl::Mode::Over);
        if (!over || EngineForcesLevelThisRound(a_center)) return vanilla;
        // [LOD] NoLowerRadius: what loads in right beside the camera keeps
        // the game's level even now. Use published camera eye so loader threads
        // never call g_worldRootCamera() concurrently with scene-graph teardown.
        RE::NiPoint3 eye{};
        const auto radius = g_noLowerRadius.load(std::memory_order_relaxed);
        if (radius && a_center && ReadPublishedEye(eye, SteadyMs(), 2000) && std::isfinite(a_radius) &&
            dtl::NearestDistance(a_center->GetDistance(eye), a_radius) < static_cast<float>(radius))
            return vanilla;
        // Below the game's level on purpose: what this node passes down is this
        // plugin's answer. A game-level answer leaves the node's own direct
        // call's record alone, so it cannot clear the "ours" that call left.
        if (t_node) t_inherited = { true, vanilla, t_node };
        return kEngineMaxLevel;
    }

    // ── ForEachTexture ───────────────────────────────────────────────────────

    using ForEachTexture_t = std::int32_t (*)(RE::BSShaderProperty*, void*);
    std::int32_t Hook_ForEachTexture(RE::BSShaderProperty* a_property, void* a_visitor)
    {
        if (Passthrough() == 2) {
            const auto table = *reinterpret_cast<const std::uintptr_t* const*>(a_property);
            return reinterpret_cast<ForEachTexture_t>(table[Addr::ForEachTextureSlot()])(a_property, a_visitor);
        }
        // Room traversal inherits a distance value and can skip the adjacent
        // GetDesired call for a child geometry. Gather that geometry directly
        // at its verified ForEach call instead of treating the visit as absent.
        if (!t_note.fresh && t_node && dtl::GetSettings().policy == 1) {
            MeasureObject(&t_node->worldBound.center, t_node->worldBound.fRadius, false);
            if (t_note.fresh && g_timeline) g_inheritedObservations.fetch_add(1, std::memory_order_relaxed);
        }
        const float outer = t_uvScale;
        const float outerSource = t_sourceUv;
        const auto* material = a_property ? a_property->material : nullptr;
        t_uvScale = 1.0f;
        t_sourceUv = 1.0f;
        if (material && REL::Module::IsVR()) {
            // FO4 VR has a single UV scale at +0x14 in a 0x28-byte base
            // material. CommonLibF4's desktop +0x1C field is the VR hash.
            const auto* uv = reinterpret_cast<const RE::NiPoint2*>(
                reinterpret_cast<const std::byte*>(material) + 0x14);
            t_uvScale = dtl::UvScale(uv->x, uv->y);
            t_sourceUv = std::min(uv->x, uv->y);
        } else if (material) {
            // Desktop alternates transform banks. This worker runs apart
            // from rendering, so keep the more detailed of the two banks.
            t_uvScale = std::min(dtl::UvScale(material->texCoordScale[0].x, material->texCoordScale[0].y),
                dtl::UvScale(material->texCoordScale[1].x, material->texCoordScale[1].y));
            t_sourceUv = std::min({ material->texCoordScale[0].x, material->texCoordScale[0].y,
                material->texCoordScale[1].x, material->texCoordScale[1].y });
        }
        const auto table = *reinterpret_cast<const std::uintptr_t* const*>(a_property);
        const auto original = reinterpret_cast<ForEachTexture_t>(table[Addr::ForEachTextureSlot()]);
        const auto result = original(a_property, a_visitor);
        t_uvScale = outer;
        t_sourceUv = outerSource;
        t_note.fresh = false;
        return result;
    }

    // ── GetTextureMaxDegradeLevel ────────────────────────────────────────────

    using GetTextureMaxDegradeLevel_t = std::uint32_t (*)(void*, const void*);
    GetTextureMaxDegradeLevel_t g_getTextureMaxDegradeLevel = nullptr;

    std::uint32_t Hook_TextureLevel(void* a_renderer, const void* a_texture)
    {
        const auto engineMax = g_getTextureMaxDegradeLevel(a_renderer, a_texture);
        if (Passthrough() == 2) return engineMax;
        // The native maximum function is constant. The enclosing functor's
        // owner is an authoritative texture identity even if its compiler
        // leaves unused argument registers containing another value.
        if (t_textureOwner) a_texture = t_textureOwner->rendererTexture;
        if (!a_texture || !t_note.fresh) {
            return engineMax;
        }

        const auto& texture = *static_cast<const EngineTexture*>(a_texture);
        const auto& header = texture.header;
        // The game's own target for this visit. The functor's visitor lost
        // its level and bias to this plugin, so it has to come from here.
        const auto gameFloor = g_qualityGuard ? t_floor : 0u;
        // A [MaxSize] cap holds the texture at least that low, as the game's
        // own level does; 0 for unsupported textures.
        const auto floor = std::max(gameFloor, t_cap);
        // [LOD] NoLowerRadius: right beside the camera, the game decides, as
        // in the passthrough arm; the bookkeeping below still runs.
        const bool gameDecides = Passthrough() == 1 || t_note.near;
        if ((header.flags & kHeaderCubemap) || header.width == 0 || header.height == 0 ||
            header.mipCount <= 1 || !TextureFormat::IsSupported(header.format)) {
            const auto objectLevel = t_visitBase != kNoVisitBase ? t_visitBase : t_note.vanilla;
            return gameDecides ? engineMax : std::max(std::min(objectLevel, engineMax), floor);
        }
        const auto& settings = dtl::GetSettings();
        const bool starfield = settings.policy == static_cast<std::uint32_t>(dtl::DetailPolicy::Starfield);
        // Extend only the proven constant native maximum on a fresh,
        // authoritative source-policy visit. All native readiness/eligibility
        // and pending-request checks still run in the original functor.
        const bool ownerMatches = t_textureOwner && t_textureOwner->rendererTexture == a_texture;
        const auto policyMaximum = starfield && ownerMatches && engineMax == kEngineMaxLevel ? g_sourceMaxLevel : engineMax;
        const auto lowest = NativeTextureLevels::Maximum(header.width, header.height,
            header.mipCount, policyMaximum, TextureFormat::IsBlockCompressed(header.format));
        const float pixels = dtl::PixelsPerRepeat(t_note.pixels, t_uvScale);
        const float priority = starfield ? dtl::StarfieldTextureRank(
            dtl::StarfieldTextureDemand(t_note.angular, t_sourceUv, t_sourceUv, t_note.nearest,
                static_cast<float>(settings.nearDistance)), true, 1.0f) :
            dtl::Priority(pixels, t_note.screenHeight, t_note.nearest, static_cast<float>(settings.nearDistance));

        std::uint8_t planned = kNotPlanned;
        bool held = false;
        bool exempt = false;
        const bool followGame = FollowsGame(settings);
        const bool exceptionsOn = !gameDecides && ownerMatches &&
            g_exceptions.load(std::memory_order_relaxed) && !g_exceptionPatterns.empty();
        const auto roundNow = g_round.load(std::memory_order_relaxed);
        const auto planVer = g_planVersion.load(std::memory_order_acquire);
        const auto headerBits = PackHeader(header);
        const auto resourceNow = reinterpret_cast<std::uint64_t>(texture.resource);
        const auto cappedNow = static_cast<std::uint8_t>(std::min(t_cap, lowest));
        const bool nativeNoDegradeNow = !ownerMatches || (t_textureOwner->flags & 0x40u) == 0;
        const bool nativePendingNow = NativeAnswer::NativeBusy(texture.pendingRequests, texture.stateFlags,
            ownerMatches && (t_textureOwner->flags & 0x10u) != 0,
            ownerMatches ? static_cast<std::uint8_t>(t_textureOwner->desiredDegradeLevel) : texture.degradeLevel,
            texture.degradeLevel, g_legacyPending);
        const auto floorByte = static_cast<std::uint8_t>(std::min<std::uint32_t>(gameFloor, kNoFloor - 1));
        auto& caches = TlsCaches();
        auto& visitSlot = caches.visits[dtl_fo4::HashPtr(a_texture) & (kTlsVisitCacheSize - 1)];

        // Zero-lock same-round fast path: when this worker already recorded this texture in the
        // current round with identical state and a dominating observation/floor, updating the
        // shard entry is a mathematical no-op.
        if (!g_timeline && !settings.timeline && visitSlot.texture == a_texture &&
            visitSlot.round == roundNow && visitSlot.planVersion == planVer &&
            visitSlot.headerBits == headerBits && visitSlot.resourceIdentity == resourceNow &&
            visitSlot.current == texture.degradeLevel && visitSlot.lowest == static_cast<std::uint8_t>(lowest) &&
            visitSlot.cap == cappedNow && visitSlot.capGeneration == t_capGeneration &&
            visitSlot.nativeNoDegrade == nativeNoDegradeNow && visitSlot.nativePending == nativePendingNow &&
            visitSlot.planned == kNotPlanned) {
            bool exemptOk = true;
            if (exceptionsOn) {
                const std::string_view ownerName = t_textureOwner->GetName();
                if (visitSlot.exemptName == ownerName.data()) {
                    exempt = visitSlot.exemptMatches;
                } else {
                    exempt = MatchesException(ownerName);
                    visitSlot.exemptName = ownerName.data();
                    visitSlot.exemptMatches = exempt;
                }
                exemptOk = !exempt || visitSlot.exempt;
            }
            const bool obsDominated = pixels <= visitSlot.maxReachPixels && priority <= visitSlot.maxReachPriority &&
                (!t_note.visible || (visitSlot.seen && pixels <= visitSlot.maxSeenPixels && priority <= visitSlot.maxSeenPriority));
            const bool floorOk = !g_qualityGuard || floorByte >= visitSlot.minFloor;
            const bool nearOk = !t_note.near || visitSlot.near;
            if (exemptOk && obsDominated && floorOk && nearOk) {
                if (ownerMatches) t_trackedUpdated = true;
            if (auto& postSlot = caches.posts[dtl_fo4::HashPtr(a_texture) & (kTlsPostCacheSize - 1)];
                postSlot.renderer == a_texture) {
                postSlot.renderer = nullptr;
            }
                planned = visitSlot.planned;
                held = visitSlot.held;
                goto answered;
            }
        }
        {
            auto&            shard = ShardOf(a_texture);
            std::scoped_lock lock(shard.lock);
            const auto round = g_round.load(std::memory_order_relaxed);

            auto& tracked = shard.textures.find_or_insert(a_texture);
            if (tracked.width != header.width || tracked.height != header.height || tracked.mips != header.mipCount ||
                tracked.format != header.format) {
                if (tracked.ticket) g_ledger.CancelChange(tracked.ticket,
                    { reinterpret_cast<std::uint64_t>(a_texture), tracked.generation });
                tracked = Tracked{};
                tracked.width = header.width;
                tracked.height = header.height;
                tracked.mips = header.mipCount;
                tracked.format = header.format;
                tracked.generation = g_generation.fetch_add(1, std::memory_order_relaxed);
                dtl::PlanEntry tmp;
                dtl::FillBytes(tmp, header.format, header.width, header.height, header.mipCount);
                tracked.bytes = tmp.bytes;
            }

            if (exceptionsOn) {
                const std::string_view ownerName = t_textureOwner->GetName();
                if (tracked.exemptName != ownerName.data()) {
                    tracked.exemptName = ownerName.data();
                    tracked.exemptMatches = MatchesException(ownerName);
                }
                exempt = tracked.exemptMatches;
            }

            if (settings.timeline && tracked.observation.lastVisit != 0 &&
                tracked.current < header.mipCount && texture.degradeLevel < header.mipCount) {
                if (texture.degradeLevel > tracked.current) {
                    g_observedLowerings.fetch_add(1, std::memory_order_relaxed);
                } else if (texture.degradeLevel < tracked.current) {
                    g_observedRestores.fetch_add(1, std::memory_order_relaxed);
                }
            }
            // Pixels mode plans directly without StreamingLedger tickets; preserve planned target across completed transitions.
            const bool hasPlan = starfield ? tracked.ticket != 0 : tracked.planned != kNotPlanned;
            const bool towardsTarget = hasPlan &&
                ((tracked.planned > tracked.current && texture.degradeLevel > tracked.current &&
                    texture.degradeLevel <= tracked.planned) ||
                 (tracked.planned < tracked.current && texture.degradeLevel < tracked.current &&
                    texture.degradeLevel >= tracked.planned));
            if (resourceNow != tracked.resourceIdentity && !towardsTarget) {
                if (tracked.ticket) g_ledger.CancelChange(tracked.ticket,
                    { reinterpret_cast<std::uint64_t>(a_texture), tracked.generation });
                tracked.ticket = 0;
                tracked.planned = kNotPlanned;
                tracked.held = false;
            }
            if (towardsTarget) {
                tracked.requestRound = round;
                tracked.requestMs = SteadyMs();
            }
            tracked.lowest = static_cast<std::uint8_t>(lowest);
            tracked.current = texture.degradeLevel;
            tracked.cap = cappedNow;
            tracked.capGeneration = t_capGeneration;
            tracked.resourceIdentity = resourceNow;
            if (g_qualityGuard) tracked.RecordFloor(round, floorByte);
            tracked.nativeNoDegrade = nativeNoDegradeNow;
            // Near or an exception: sticky for this round and predecessor so a distant object sharing the texture
            // does not clear protection within the same traversal round.
            if (t_note.near) tracked.nearRound = round;
            if (exempt) tracked.exemptRound = round;
            tracked.nativePending = nativePendingNow;
            if (ownerMatches) t_trackedUpdated = true;
            if (auto& postSlot = caches.posts[dtl_fo4::HashPtr(a_texture) & (kTlsPostCacheSize - 1)];
                postSlot.renderer == a_texture) {
                postSlot.renderer = nullptr;
            }
            if (tracked.ticket && tracked.current == tracked.planned && !tracked.nativePending) {
                g_ledger.CompleteChange(tracked.ticket,
                    { reinterpret_cast<std::uint64_t>(a_texture), tracked.generation });
                g_completedRequests.fetch_add(1, std::memory_order_relaxed);
                tracked.ticket = 0;
                tracked.held = tracked.held && NativeAnswer::Holds(tracked.current, floor);
            } else if (tracked.ticket && !tracked.nativePending && round - tracked.requestRound > 2 &&
                ElapsedMs(SteadyMs(), tracked.requestMs) >= 1500u) {
                // A suggested native target is not proof the engine accepted
                // a request. Retry after two traversals without any progress.
                g_ledger.CancelChange(tracked.ticket,
                    { reinterpret_cast<std::uint64_t>(a_texture), tracked.generation });
                g_cancelledRequests.fetch_add(1, std::memory_order_relaxed);
                static std::atomic<std::uint32_t> reported{ 0 };
                if (settings.timeline && reported.fetch_add(1, std::memory_order_relaxed) < 12) {
                    logger::info("Native target unfulfilled: name={} {}x{} mips={} format={} headerFlags={} "
                        "ownerFlags={} resourceFlags={} current={} suggested={} nativeDesired={}",
                        t_textureOwner ? t_textureOwner->GetName() : std::string_view{},
                        header.width, header.height, header.mipCount, header.format, header.flags,
                        t_textureOwner ? t_textureOwner->flags : 0, texture.stateFlags, tracked.current, tracked.planned,
                        t_textureOwner ? static_cast<int>(t_textureOwner->desiredDegradeLevel) : -1);
                }
                tracked.ticket = 0;
                tracked.planned = kNotPlanned;
                tracked.held = tracked.held && NativeAnswer::Holds(tracked.current, floor);
            }
            bool recentGpu = false;
            if (starfield && tracked.gpuFrame != 0) {
                const auto frame = g_frames.load(std::memory_order_relaxed);
                recentGpu = frame >= tracked.gpuFrame && frame - tracked.gpuFrame <= 2;
            }
            // Initial GPU integration can retain additional detail. Unknown
            // slots/views retain native CPU coverage until classified.
            tracked.observation.Visit(round, t_note.visible || recentGpu, pixels,
                recentGpu ? std::max(priority, tracked.gpuDemand) : priority);
            if (starfield && tracked.planned != kNotPlanned && tracked.planned > tracked.current &&
                !tracked.emergencyRequest && RequestDemand::Stronger(tracked.requestDemand, DemandNow(tracked, round))) {
                if (tracked.ticket) g_ledger.CancelChange(tracked.ticket,
                    { reinterpret_cast<std::uint64_t>(a_texture), tracked.generation });
                tracked.ticket = 0;
                tracked.planned = kNotPlanned;
                tracked.held = tracked.held && NativeAnswer::Holds(tracked.current, floor);
                g_staleDemand.fetch_add(1, std::memory_order_relaxed);
            }
            planned = tracked.planned;
            held = tracked.held;
            if (!g_timeline && !settings.timeline && tracked.ticket == 0 && tracked.planned == kNotPlanned &&
                tracked.gpuFrame == 0) {
                visitSlot.texture = a_texture;
                visitSlot.round = round;
                visitSlot.planVersion = planVer;
                visitSlot.headerBits = headerBits;
                visitSlot.resourceIdentity = resourceNow;
                visitSlot.exemptName = tracked.exemptName;
                visitSlot.exemptMatches = tracked.exemptMatches;
                visitSlot.maxReachPixels = tracked.observation.reachPixels[0];
                visitSlot.maxReachPriority = tracked.observation.reach[0];
                visitSlot.seen = tracked.observation.lastSeen == round;
                visitSlot.maxSeenPixels = visitSlot.seen ? tracked.observation.pixels[0] : -1.0f;
                visitSlot.maxSeenPriority = visitSlot.seen ? tracked.observation.priority[0] : -1.0f;
                visitSlot.minFloor = g_qualityGuard && tracked.floorRound == round ? tracked.floor[0] : kNoFloor;
                visitSlot.lowest = tracked.lowest;
                visitSlot.current = tracked.current;
                visitSlot.cap = tracked.cap;
                visitSlot.capGeneration = tracked.capGeneration;
                visitSlot.planned = tracked.planned;
                visitSlot.held = tracked.held;
                visitSlot.nativePending = tracked.nativePending;
                visitSlot.nativeNoDegrade = tracked.nativeNoDegrade;
                visitSlot.near = tracked.nearRound == round;
                visitSlot.exempt = tracked.exemptRound == round;
            }
            if (g_timeline) {
                if (!tracked.diagnosis) tracked.diagnosis = std::make_unique<Tracked::Diagnosis>();
                // Named once its owner is first seen; the inventory line lists the scene's textures.
                if (ownerMatches && tracked.diagnosis->name.empty()) {
                    auto& name = tracked.diagnosis->name;
                    name = t_textureOwner->GetName();
                    std::string lower(name);
                    std::ranges::transform(lower, lower.begin(),
                        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    tracked.diagnosis->barrel = lower.find("barrel") != std::string::npos;
                    if (!name.empty()) {
                        logger::info("[lod-name] name={} size={}x{} mips={} format={}",
                            name, header.width, header.height, header.mipCount, header.format);
                    }
                }
                auto& diagnosis = *tracked.diagnosis;
                diagnosis.visit = t_visit;
                diagnosis.objectLevel = static_cast<std::uint8_t>(std::min<std::uint32_t>(t_note.vanilla, kNotPlanned));
                diagnosis.visitFloor = static_cast<std::uint8_t>(std::min<std::uint32_t>(gameFloor, kNotPlanned));
                diagnosis.answer = starfield ? static_cast<std::uint8_t>(NativeAnswer::Level(
                    { planned, held, texture.degradeLevel, lowest, floor, followGame })) : kNotPlanned;
                diagnosis.ownerFlags = ownerMatches ? t_textureOwner->flags : 0;
                diagnosis.ownerDesired = ownerMatches ? static_cast<std::uint8_t>(t_textureOwner->desiredDegradeLevel) : 0;
                diagnosis.stateFlags = texture.stateFlags;
                diagnosis.nativeRequests = texture.pendingRequests;
            }
        }

        answered:
        if (g_timeline) g_texturesAnswered.fetch_add(1, std::memory_order_relaxed);
        // The full-work test arm: everything above ran, the game decides.
        if (gameDecides) return engineMax;
        // An exception: the game's own level for this visit, or a size limit the player chose. The Starfield visit
        // gave the visitor this plugin's maximum, so the game's level has to come from here.
        // The Pixels visit gave the object this plugin's maximum too (MeasureObject): the measured level stands in.
        if (exempt)
            return std::max<std::uint32_t>(std::min<std::uint32_t>(starfield ? t_floor : t_note.vanilla, lowest), t_cap);
        // Starfield-mode changes must first reserve a session request. The
        // native renderer can still make its own independent transitions.
        // Never more detail than the game's own level for it: the game's own
        // distance lowering still happens, and nothing is held above it.
        if (starfield) return NativeAnswer::Level({ planned, held, texture.degradeLevel, lowest, floor, followGame });
        if (planned != kNotPlanned) {
            return std::max(std::min<std::uint32_t>(planned, lowest), floor);
        }

        // Not planned yet, for at most one cycle. Out of view, the engine's
        // own level; in view, only lower until the planner pays for upgrades.
        if (!t_note.visible) {
            return std::max(std::min(t_note.vanilla, lowest), floor);
        }
        const auto wanted = WantedNow(std::min(header.width, header.height), pixels, priority, lowest);
        return std::max(std::min(std::max<std::uint32_t>(wanted, texture.degradeLevel), lowest), floor);
    }

    using TextureFunctor_t = std::uint64_t (*)(void*, RE::NiTexture*);
    TextureFunctor_t g_textureFunctor = nullptr;

    std::uint64_t Hook_TextureFunctor(void* visitor, RE::NiTexture* owner)
    {
        const bool batchedBefore = owner && (owner->flags & 0x10u) != 0;
        if (Passthrough() == 2) {
            const auto result = g_textureFunctor(visitor, owner);
            if (owner && !batchedBefore && (owner->flags & 0x10u) != 0) RecordBatchAdd();
            return result;
        }
        const auto outer = t_textureOwner;
        t_textureOwner = owner;
        // All four verified functors read only through offset0x23 and never
        // mutate the visitor or pass it elsewhere. Preserve its flags while
        // removing the inherited room/bias clamp for a valid source-policy
        // observation. Native same-round owner demand, readiness and queue
        // checks remain in the original function.
        alignas(8) std::array<std::byte, 0x28> scopedVisitor{};
        const auto outerFloor = t_floor;
        const auto outerVisitBase = t_visitBase;
        const auto outerVisit = t_visit;
        const auto outerCap = t_cap;
        const auto outerCapGen = t_capGeneration;
        const auto outerTrackedUpdated = t_trackedUpdated;
        t_floor = 0;
        t_visitBase = kNoVisitBase;
        t_visit = {};
        t_trackedUpdated = false;
        const auto flagsBefore = owner ? owner->flags : 0u;
        const auto desiredBefore = owner ? static_cast<std::uint8_t>(owner->desiredDegradeLevel) : std::uint8_t{ 0 };
        const bool near = t_note.fresh && t_note.near;
        // Near the player too: the radius only stops this plugin's lowering, a size limit the player chose still
        // holds (else textures would flip between capped and full size, each flip a re-create, as you walk).
        const auto capResult = CapFor(owner);
        t_cap = capResult.levels;
        t_capGeneration = capResult.generation;
        if (visitor && owner && t_note.fresh && dtl::GetSettings().policy == 1) {
            // The game's own target, as ProcessObjects::Func1 computes it:
            // the object's level, plus the room bias for a degradable
            // texture unless the bias is the 100 sentinel, at most 3. The
            // visitor holds this plugin's answer, not the game's, after a
            // direct call, or when a room this plugin answered passed it down:
            // the engine's level for that object or room stands in for it.
            std::uint32_t raw = 0, bias = 0;
            std::memcpy(&raw, static_cast<const std::byte*>(visitor) + 0x18, sizeof(raw));
            std::memcpy(&bias, static_cast<const std::byte*>(visitor) + 0x20, sizeof(bias));
            const bool inheritedOurs = !t_note.direct && t_inherited.ours;
            const auto base = NativeLimits::VisitBase(raw, t_note.direct, t_note.vanilla, inheritedOurs,
                t_inherited.vanilla);
            const bool degradable = (owner->flags & 0x40u) != 0;
            t_floor = NativeLimits::GameLevel(base, bias, degradable, kEngineMaxLevel);
            t_visitBase = base;
            if (g_timeline) {
                t_visit.base = static_cast<std::uint8_t>(std::min<std::uint32_t>(raw, 0xFF));
                t_visit.bias = static_cast<std::uint8_t>(std::min<std::uint32_t>(bias, 0xFF));
                t_visit.suppress = *(static_cast<const std::uint8_t*>(visitor) + 0x1E);
                t_visit.direct = t_note.direct;
            }

            // The full-work test arm keeps the game's own visitor, as does
            // anything within [LOD] NoLowerRadius.
            if (Passthrough() != 1 && !near) {
                std::memcpy(scopedVisitor.data(), visitor, 0x24);
                const std::uint32_t maximum = g_sourceMaxLevel, noBias = 0;
                std::memcpy(scopedVisitor.data() + 0x18, &maximum, sizeof(maximum));
                std::memcpy(scopedVisitor.data() + 0x20, &noBias, sizeof(noBias));
                visitor = scopedVisitor.data();
                if (g_timeline) g_scopedVisitors.fetch_add(1, std::memory_order_relaxed);
            } else if (t_cap > t_floor) {
                // Within [LOD] NoLowerRadius the game decides, within a size limit the player chose: the cap
                // replaces the level, with no bias (the test arm's cap is always 0).
                std::memcpy(scopedVisitor.data(), visitor, 0x24);
                const std::uint32_t capped = t_cap, noBias = 0;
                std::memcpy(scopedVisitor.data() + 0x18, &capped, sizeof(capped));
                std::memcpy(scopedVisitor.data() + 0x20, &noBias, sizeof(noBias));
                visitor = scopedVisitor.data();
            } else if (inheritedOurs) {
                // Within [LOD] NoLowerRadius or the test arm the game decides,
                // with its own level, not the one this plugin gave the room.
                std::memcpy(scopedVisitor.data(), visitor, 0x24);
                std::memcpy(scopedVisitor.data() + 0x18, &base, sizeof(base));
                visitor = scopedVisitor.data();
            }
        } else if (const bool inheritedOurs = t_inherited.ours && !(t_note.fresh && t_note.direct);
                   visitor && owner && (t_cap || inheritedOurs)) {
            // Any other visit keeps the game's level, which the native
            // maximum can only lower. A room this plugin answered passed its
            // answer down, not the game's: the room's engine level replaces it
            // (unmeasured children, and the Pixels policy, which does not
            // measure them). A [MaxSize] cap above the level replaces it in
            // turn, with no bias; the native checks still run.
            std::uint32_t raw = 0, bias = 0;
            std::memcpy(&raw, static_cast<const std::byte*>(visitor) + 0x18, sizeof(raw));
            std::memcpy(&bias, static_cast<const std::byte*>(visitor) + 0x20, sizeof(bias));
            const auto base = NativeLimits::VisitBase(raw, false, 0, inheritedOurs, t_inherited.vanilla);
            if (t_cap > NativeLimits::GameLevel(base, bias, (owner->flags & 0x40u) != 0, kEngineMaxLevel)) {
                std::memcpy(scopedVisitor.data(), visitor, 0x24);
                const std::uint32_t capped = t_cap, noBias = 0;
                std::memcpy(scopedVisitor.data() + 0x18, &capped, sizeof(capped));
                std::memcpy(scopedVisitor.data() + 0x20, &noBias, sizeof(noBias));
                visitor = scopedVisitor.data();
            } else if (base != raw) {
                std::memcpy(scopedVisitor.data(), visitor, 0x24);
                std::memcpy(scopedVisitor.data() + 0x18, &base, sizeof(base));
                visitor = scopedVisitor.data();
            }
        }
        // Classified before the native call: it may queue a level change.
        auto coverage = kCoverageClasses;
        std::uint64_t residentBytes = 0;
        if (g_timeline && owner) {
            if (!owner->rendererTexture) coverage = kNoRenderer;
            else {
                const auto& engine = *reinterpret_cast<const EngineTexture*>(owner->rendererTexture);
                const auto& header = engine.header;
                // The native functor returns early for a texture without the
                // allow-degrade flag that sits at full detail.
                coverage = (owner->flags & 0x40u) == 0 && engine.degradeLevel == 0 ? kNativeFixed :
                    t_note.fresh && dtl::GetSettings().policy == 1 ? kOffered : kUnmeasured;
                if (TextureFormat::IsSupported(header.format) && engine.degradeLevel < header.mipCount)
                    residentBytes = TextureFormat::ChainBytes(header.format, header.width, header.height,
                        engine.degradeLevel, header.mipCount - engine.degradeLevel);
            }
        }
        const auto result = g_textureFunctor(visitor, owner);
        const bool trackedUpdated = t_trackedUpdated;
        t_textureOwner = outer;
        t_floor = outerFloor;
        t_visitBase = outerVisitBase;
        t_visit = outerVisit;
        t_cap = outerCap;
        t_capGeneration = outerCapGen;
        t_trackedUpdated = outerTrackedUpdated;
        if (coverage == kNoRenderer) {
            const auto round = g_round.load(std::memory_order_relaxed);
            g_coverageTextures[round & 1][kNoRenderer].fetch_add(1, std::memory_order_relaxed);
        }
        const bool batched = owner && (owner->flags & 0x10u) != 0;
        if (batched && !batchedBefore) RecordBatchAdd();
        const bool nativeFixedAtZero = owner && owner->rendererTexture &&
            (owner->flags & 0x40u) == 0 &&
            reinterpret_cast<const EngineTexture*>(owner->rendererTexture)->degradeLevel == 0;
        const bool flagsOrDesiredChanged = owner && (owner->flags != flagsBefore ||
            static_cast<std::uint8_t>(owner->desiredDegradeLevel) != desiredBefore);
        const bool needPostUpdate = owner && owner->rendererTexture &&
            (coverage != kCoverageClasses || (!trackedUpdated && !nativeFixedAtZero) || flagsOrDesiredChanged);
        if (needPostUpdate) {
            const void* renderer = owner->rendererTexture;
            const std::size_t ptrHash = dtl_fo4::HashPtr(renderer);
            if (flagsOrDesiredChanged) {
                // Keep per-thread visit cache coherent with post-visit nativePending/nativeNoDegrade writes.
                auto& vSlot = TlsCaches().visits[ptrHash & (kTlsVisitCacheSize - 1)];
                if (vSlot.texture == renderer) vSlot.texture = nullptr;
            }
            const bool noDegradeNow = (owner->flags & 0x40u) == 0;
            const auto& engine = *reinterpret_cast<const EngineTexture*>(renderer);
            const bool pendingNow = g_legacyPending ? batched :
                NativeAnswer::NativeBusy(engine.pendingRequests, engine.stateFlags,
                    batched, static_cast<std::uint8_t>(owner->desiredDegradeLevel), engine.degradeLevel, false);
            const auto roundNow = g_round.load(std::memory_order_relaxed);
            const auto planVer = g_planVersion.load(std::memory_order_acquire);
            auto& postSlot = TlsCaches().posts[ptrHash & (kTlsPostCacheSize - 1)];
            const bool skipUnchangedEarlyOut = coverage == kCoverageClasses && !flagsOrDesiredChanged &&
                postSlot.renderer == renderer && postSlot.round == roundNow && postSlot.planVersion == planVer &&
                postSlot.noDegrade == noDegradeNow && postSlot.pending == pendingNow;
            if (!skipUnchangedEarlyOut) {
                // Native TryAddToBatch changes this flag AFTER GetTextureMax's
                // call. Observe the accepted batch on the same native visit.
                auto& shard = ShardOf(renderer);
                std::scoped_lock lock(shard.lock);
                if (auto* tracked = shard.textures.find(renderer)) {
                    tracked->nativeNoDegrade = noDegradeNow;
                    if (g_legacyPending) {
                        if (batched) tracked->nativePending = true;
                    } else {
                        // The queued level is the round's minimum so far: the
                        // latest visit knows best whether the batch does anything.
                        tracked->nativePending = pendingNow;
                    }
                }
                if (coverage != kCoverageClasses) {
                    const auto round = g_round.load(std::memory_order_relaxed);
                    if (auto& last = shard.coverage[renderer]; last != round) {
                        last = round;
                        g_coverageTextures[round & 1][coverage].fetch_add(1, std::memory_order_relaxed);
                        g_coverageBytes[round & 1][coverage].fetch_add(residentBytes, std::memory_order_relaxed);
                    }
                }
                if (coverage == kCoverageClasses && !flagsOrDesiredChanged) {
                    postSlot = { renderer, roundNow, planVer, noDegradeNow, pendingNow };
                }
            }
        }
        return result;
    }

    // ── UpdateRec ────────────────────────────────────────────────────────────

    using UpdateRec_t = std::int32_t (*)(void*, void*);
    UpdateRec_t g_updateRec = nullptr;

    // A node's own textures are walked right after its own level call, never
    // across a nested UpdateRec, so a note never needs to outlive one.
    std::int32_t Hook_UpdateRec(void* a_stage, void* a_node)
    {
        const bool outermost = t_recDepth++ == 0;
        // Nothing outside this traversal (the always-render pass) passes a level down into it.
        if (outermost) {
            t_inherited = {};
            t_hasCachedView = false;
        }
        const auto begun = outermost ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        const auto outerNode = t_node;
        const auto outerInherited = t_inherited;
        t_node = static_cast<RE::NiAVObject*>(a_node);
        t_note.fresh = false;
        const auto result = g_updateRec(a_stage, a_node);
        t_node = outerNode;
        t_inherited = outerInherited;
        t_note.fresh = false;
        --t_recDepth;
        if (outermost) {
            t_hasCachedView = false;
            if (auto* slot = StageSlot()) {
                slot->nanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - begun).count()), std::memory_order_relaxed);
                slot->calls.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return result;
    }

    using StartTextureRound_t = void (*)();
    StartTextureRound_t g_startTextureRound = nullptr;

    // ── Round throttle (test arm, OG only) ──────────────────────────────────
    // The native pass starts its next round as soon as the last one's batch
    // is processed, 7-10 times a second in a still scene, re-batching mostly
    // unchanged levels. TextureUpdateStart::Update returning true ends the
    // pass for this frame, as it does while the batch is still in flight.

    std::int64_t SteadyNowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    using StageUpdate_t = bool (*)(void*);
    StageUpdate_t g_textureUpdateStart = nullptr;
    std::uint32_t g_minRoundMs = 0;
    std::atomic<std::int64_t> g_roundStartedMs{ 0 };
    std::atomic<std::uint64_t> g_throttledFrames{ 0 };
    const volatile std::uint8_t* g_forcedUpdate = nullptr;

    bool Hook_TextureUpdateStart(void* a_stage)
    {
        // Never during ForceUpdateTextures (loads, teleports): it needs the
        // whole pass at once.
        if (g_minRoundMs && !(g_forcedUpdate && *g_forcedUpdate)) {
            const auto started = g_roundStartedMs.load(std::memory_order_relaxed);
            if (started && SteadyNowMs() - started < static_cast<std::int64_t>(g_minRoundMs)) {
                g_throttledFrames.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }
        return g_textureUpdateStart(a_stage);
    }

    void InstallRoundThrottle(std::uint32_t a_minRoundMs)
    {
        if (REL::Module::IsNG() || REL::Module::IsVR()) {
            logger::warn("Round throttle: OG 1.10.163 only; not installed");
            return;
        }
        const auto vtable = Addr::Resolve(Addr::TextureUpdateStartVtable);
        const auto update = Addr::Resolve(Addr::TextureUpdateStartUpdate);
        const auto forced = Addr::Resolve(Addr::ForcedTextureUpdate);
        auto* slot = reinterpret_cast<std::uintptr_t*>(vtable);
        if (!vtable || !update || !forced || *slot != update) {
            logger::warn("Round throttle: TextureUpdateStart vtable slot does not hold its Update; not installed");
            return;
        }
        std::uint32_t protection{};
        if (!REX::W32::VirtualProtect(slot, sizeof(*slot), REX::W32::PAGE_READWRITE, &protection)) {
            logger::warn("Round throttle: vtable not writable; not installed");
            return;
        }
        g_textureUpdateStart = reinterpret_cast<StageUpdate_t>(update);
        g_forcedUpdate = reinterpret_cast<const volatile std::uint8_t*>(forced);
        g_minRoundMs = a_minRoundMs;
        *slot = reinterpret_cast<std::uintptr_t>(&Hook_TextureUpdateStart);
        std::uint32_t ignored{};
        REX::W32::VirtualProtect(slot, sizeof(*slot), protection, &ignored);
        logger::info("Round throttle installed: at most one native texture round per {} ms, never while forced",
            a_minRoundMs);
    }

    void Hook_StartTextureRound()
    {
        g_startTextureRound();
        g_roundStartedMs.store(SteadyNowMs(), std::memory_order_relaxed);
        g_roundThread.store(ThreadTag(), std::memory_order_relaxed);
        const auto round = g_round.fetch_add(1, std::memory_order_relaxed) + 1;
        if (g_timeline) {
            for (auto& count : g_coverageTextures[round & 1]) count.store(0, std::memory_order_relaxed);
            for (auto& bytes : g_coverageBytes[round & 1]) bytes.store(0, std::memory_order_relaxed);
        }
        t_note.fresh = false;
    }

    // ── Planning ─────────────────────────────────────────────────────────────

    std::uint64_t SteadyMs()
    {
        return 1 + static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    std::uint32_t ElapsedMs(std::uint64_t a_now, std::uint64_t a_then)
    {
        if (a_then == 0) return dtl::kLongAgoMs;
        return static_cast<std::uint32_t>(std::min<std::uint64_t>(a_now > a_then ? a_now - a_then : 0, dtl::kLongAgoMs - 1));
    }

    // One cycle over every tracked texture: the shared planner decides, and
    // the update stage hands out its answers from the next visit on.
    void SnapshotEntries(std::vector<dtl::PlanEntry>& entries)
    {
        static std::size_t lastCount = 0;  // planner thread only
        entries.clear();
        if (entries.capacity() < lastCount + 64) entries.reserve(lastCount + lastCount / 8 + 64);
        const auto nowMs = SteadyMs();
        const auto safetyMargin = dtl::GetSettings().safetyMargin;
        // By distance, every visit counts, in view or not.
        const bool byDistance = dtl::GetSettings().unseen == static_cast<std::uint32_t>(dtl::Unseen::ByDistance);
        const bool radiusOn = g_noLowerRadius.load(std::memory_order_relaxed) != 0;
        const bool exemptOn = g_exceptions.load(std::memory_order_relaxed);
        const auto capGen = LoadLimitState().generation;
        for (auto& shard : g_shards) {
            std::scoped_lock lock(shard.lock);
            const auto round = g_round.load(std::memory_order_relaxed);
            bool erasedAny = false;
            shard.textures.erase_if([&](const void* a_key, Tracked& tracked) -> bool {
                if (round - tracked.observation.lastVisit > 2) {
                    if (tracked.ticket) g_ledger.CancelChange(tracked.ticket,
                        { reinterpret_cast<std::uint64_t>(a_key), tracked.generation });
                    erasedAny = true;
                    return true;
                }
                tracked.observation.Advance(round);

                const float pixels = byDistance ? tracked.observation.ReachPixels() : tracked.observation.Pixels();
                const float priority = byDistance ? tracked.observation.Reach() : tracked.observation.Priority();

                dtl::PlanEntry entry;
                entry.key = reinterpret_cast<std::uint64_t>(a_key);
                entry.generation = tracked.generation;
                entry.resourceIdentity = tracked.resourceIdentity;
                // Within [LOD] NoLowerRadius or Exceptions the game decides: nothing to plan.
                entry.pending = tracked.ticket != 0 || tracked.nativePending || !tracked.resourceIdentity ||
                    tracked.NearOrExempt(round, radiusOn, exemptOn);
                entry.noDegrade = tracked.nativeNoDegrade;
                entry.seen = tracked.observation.Seen(round);
                entry.priority = priority;
                entry.current = static_cast<std::uint8_t>(std::min<std::uint32_t>(tracked.current, dtl::kMaxPlanLevel));
                entry.previous = tracked.planned != kNotPlanned ? tracked.planned : entry.current;
                entry.lowest = tracked.lowest;
                entry.wanted = static_cast<std::uint8_t>(
                    WantedNow(std::min(tracked.width, tracked.height), pixels, priority, tracked.lowest));
                entry.bytes = tracked.bytes;

                // Timed here, once a cycle, rather than on every native visit.
                if (entry.seen) tracked.lastSeenMs = nowMs;
                if (tracked.snapshotLevel != tracked.current) {
                    if (tracked.snapshotLevel != kNotPlanned) {
                        tracked.lastChangeMs = nowMs;
                        if (tracked.current < tracked.snapshotLevel) tracked.lastRaiseMs = nowMs;
                    }
                    tracked.snapshotLevel = tracked.current;
                }
                entry.unseenMs = entry.seen ? 0 : ElapsedMs(nowMs, tracked.lastSeenMs);
                entry.sinceChangeMs = ElapsedMs(nowMs, tracked.lastChangeMs);
                entry.sinceRaiseMs = ElapsedMs(nowMs, tracked.lastRaiseMs);
                if (g_qualityGuard) {
                    const auto floor = tracked.Floor(round);
                    entry.minLevel = floor;
                    // The game holds it lower than this plugin's levels reach:
                    // its own streamer has it, and the visit answers its level.
                    if (floor > entry.lowest) entry.pending = true;
                    // On screen, never past what the screen can show.
                    const dtl::Policy policy{ safetyMargin, entry.lowest };
                    entry.seenCap = static_cast<std::uint8_t>(dtl::WantedLevel(policy,
                        std::min(tracked.width, tracked.height), pixels, priority >= 2.0f));
                }
                // [MaxSize] [MipSkip]: never planned with more detail than its current cap.
                const auto cap = tracked.capGeneration == capGen ? tracked.cap : std::uint8_t{ 0 };
                entry.minLevel = std::max(entry.minLevel, cap);
                // [Smoothing] UpgradeHoldSpeed: moving fast, nothing gains detail.
                if (g_upgradeHold.load(std::memory_order_relaxed))
                    entry.minLevel = std::max(entry.minLevel, entry.current);
                if (tracked.diagnosis) {
                    auto& diagnosis = *tracked.diagnosis;
                    diagnosis.snapshotted = true;
                    diagnosis.pending = entry.pending;
                    diagnosis.seenCap = g_qualityGuard ? entry.seenCap : kNotPlanned;
                    diagnosis.minLevel = g_qualityGuard ? entry.minLevel : kNotPlanned;
                    diagnosis.rankLevel = entry.wanted;
                    diagnosis.pixels = pixels;
                    diagnosis.priority = priority;
                }

                entries.push_back(entry);
                return false;
            });
            if (erasedAny) g_planVersion.fetch_add(1, std::memory_order_release);
            if (g_timeline)
                std::erase_if(shard.coverage, [round](const auto& item) { return round - item.second > 2; });
        }
        lastCount = entries.size();
    }

    void Plan()
    {
        static std::vector<dtl::PlanEntry> entries;  // planner thread only
        static std::array<std::vector<std::size_t>, kShards> byShard;  // planner thread only
        SnapshotEntries(entries);
        // Honor pending (including NearOrExempt), minLevel (size caps/floor), and noDegrade in Policy 0.
        std::erase_if(entries, [](const dtl::PlanEntry& e) { return e.pending; });
        for (auto& entry : entries) {
            entry.wanted = std::max(entry.wanted, entry.minLevel);
            entry.previous = std::max(entry.previous, entry.minLevel);
            if (entry.noDegrade) entry.lowest = entry.current;
        }
        const auto result = dtl::budget::PlanCycle(entries);
        g_mode.store(static_cast<std::uint8_t>(result.mode), std::memory_order_relaxed);
        // [Smoothing] UpgradeHoldSpeed: this planner does not read minLevel.
        const bool hold = g_upgradeHold.load(std::memory_order_relaxed);
        const auto nowMs = SteadyMs();

        for (auto& bucket : byShard) bucket.clear();
        for (std::size_t i = 0; i < entries.size(); ++i) {
            byShard[ShardIndex(reinterpret_cast<const void*>(entries[i].key))].push_back(i);
        }
        bool anyPlannedChange = false;
        for (std::size_t s = 0; s < g_shards.size(); ++s) {
            if (byShard[s].empty()) continue;
            auto& shard = g_shards[s];
            std::scoped_lock lock(shard.lock);
            for (const auto idx : byShard[s]) {
                const auto& entry = entries[idx];
                const auto* texture = reinterpret_cast<const void*>(entry.key);
                auto* tracked = shard.textures.find(texture);
                if (!tracked || tracked->generation != entry.generation ||
                    tracked->resourceIdentity != entry.resourceIdentity)
                    continue;
                if (hold && entry.planned < tracked->current) continue;
                if (tracked->planned == entry.planned) continue;
                if (entry.planned != tracked->current && !g_changeRate.Take(nowMs)) continue;
                tracked->planned = entry.planned;
                anyPlannedChange = true;
            }
        }
        if (anyPlannedChange) g_planVersion.fetch_add(1, std::memory_order_release);
    }

    dtl::RequestReceipt AcceptRequest(void*, const dtl::PlanRequest& request)
    {
        if (Passthrough() == 2) return { dtl::RequestStatus::Rejected, 0 };
        const auto* texture = reinterpret_cast<const void*>(request.identity.key);
        const bool radiusOn = g_noLowerRadius.load(std::memory_order_relaxed) != 0;
        const bool exemptOn = g_exceptions.load(std::memory_order_relaxed);
        const auto capGen = LoadLimitState().generation;
        auto& shard = ShardOf(texture);
        std::scoped_lock lock(shard.lock);
        auto* found = shard.textures.find(texture);
        if (!found) return { dtl::RequestStatus::Stale, 0 };
        auto& tracked = *found;
        if (tracked.generation != request.identity.generation ||
            tracked.resourceIdentity != request.resourceIdentity || tracked.current != request.current)
            return { dtl::RequestStatus::Stale, 0 };
        const auto round = g_round.load(std::memory_order_relaxed);
        if (tracked.ticket || tracked.nativePending || !tracked.resourceIdentity || request.target > tracked.lowest ||
            tracked.NearOrExempt(round, radiusOn, exemptOn))
            return { dtl::RequestStatus::Rejected, 0 };
        // Moving fast: no raises (the snapshot already held them).
        if (request.target < request.current && g_upgradeHold.load(std::memory_order_relaxed))
            return { dtl::RequestStatus::Rejected, 0 };
        if (tracked.nativeNoDegrade && request.target > tracked.current)
            return { dtl::RequestStatus::Rejected, 0 };
        // Never more detail than the game's own level: the visit would not
        // answer it, and the request would wait out its retries for nothing.
        const auto trackedFloor = tracked.Floor(round);
        if (g_qualityGuard && request.target < request.current && request.target < trackedFloor)
            return { dtl::RequestStatus::Rejected, 0 };
        // Nor more than a [MaxSize] cap allows.
        const auto cap = tracked.capGeneration == capGen ? tracked.cap : std::uint8_t{ 0 };
        if (request.target < cap) return { dtl::RequestStatus::Rejected, 0 };
        if (NativeAnswer::StaleFollow(FollowsGame(dtl::GetSettings()), request.current, request.target,
                std::max<std::uint32_t>(trackedFloor, cap)))
            return { dtl::RequestStatus::Stale, 0 };
        tracked.observation.Advance(round);
        const auto now = DemandNow(tracked, round);
        const auto snapshot = std::lower_bound(g_cycleDemand.begin(), g_cycleDemand.end(), request.identity.key,
            [](const auto& a_item, std::uint64_t a_key) { return a_item.first < a_key; });
        const bool emergency = request.reason == dtl::RequestReason::Emergency;
        if (snapshot == g_cycleDemand.end() || snapshot->first != request.identity.key ||
            (request.target > request.current && !emergency && RequestDemand::Stronger(snapshot->second, now)))
            return { dtl::RequestStatus::Stale, 0 };
        // Each accepted change becomes a re-create on the game's creation thread.
        const auto nowMs = SteadyMs();
        if (!g_changeRate.Take(nowMs)) return { dtl::RequestStatus::Rejected, 0 };
        tracked.planned = request.target;
        const auto floorCap = std::max<std::uint32_t>(trackedFloor, cap);
        tracked.held = request.target < request.current
            ? (tracked.held || NativeAnswer::Holds(request.target, floorCap))
            : NativeAnswer::Holds(request.target, floorCap);
        tracked.requestRound = g_round.load(std::memory_order_relaxed);
        tracked.requestMs = nowMs;
        tracked.requestDemand = now;
        tracked.emergencyRequest = emergency;
        tracked.ticket = g_ledger.Request(request.identity, tracked.bytes[request.current], tracked.bytes[request.target]);
        g_planVersion.fetch_add(1, std::memory_order_release);
        g_requests.fetch_add(1, std::memory_order_relaxed);
        // This reserves the plugin's suggested change; the native visit may
        // decline or delay it. No requested delta is counted as physical free.
        return { dtl::RequestStatus::AcceptedPending, request.estimatedBytes };
    }

    // Test arms only: once, SyntheticPressureFromS after the world began
    // rendering, the usage reading gains what puts it SyntheticPressureMB over
    // the line, for SyntheticPressureForS. Lowering then frees real memory as
    // under real pressure; afterwards refill has to bring everything back.
    void UpdateSyntheticPressure()
    {
        enum class Phase { Waiting, On, Done };
        static Phase phase = Phase::Waiting;  // planner thread only
        const auto& settings = dtl::GetSettings();
        const auto start = g_worldStartMs.load(std::memory_order_relaxed);
        if (!settings.syntheticPressureMB || phase == Phase::Done || start == 0) return;
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count() - start;
        const auto from = static_cast<std::int64_t>(settings.syntheticPressureFromS) * 1000;
        const auto until = from + static_cast<std::int64_t>(settings.syntheticPressureForS) * 1000;
        if (phase == Phase::Waiting && elapsed >= from) {
            const auto budget = dtl::budget::Current();
            if (budget.line == 0) return;  // no reading yet
            const std::uint64_t extra = (budget.line > budget.usage ? budget.line - budget.usage : 0) +
                (static_cast<std::uint64_t>(settings.syntheticPressureMB) << 20);
            dtl::budget::SetSyntheticUsage(extra);
            phase = Phase::On;
            logger::info("[lod-synthetic] on: extra {} MB, usage {} MB, line {} MB, {} s after the world began",
                extra >> 20, budget.usage >> 20, budget.line >> 20, elapsed / 1000);
        } else if (phase == Phase::On && elapsed >= until) {
            dtl::budget::SetSyntheticUsage(0);
            phase = Phase::Done;
            logger::info("[lod-synthetic] off, {} s after the world began", elapsed / 1000);
        }
    }

    // [Budget] SteerUpgradeLimit: tight or over, and for RefillCalmMs after,
    // the game's own streamer may raise textures only into the room left
    // under the budget line; after a calm, the game's own limit. Planner
    // thread only.
    // Planner thread only, except OnFrame's hand-back when switched off, after the planner's last job.
    std::uint64_t g_writtenUpgradeLimit = 0, g_gameUpgradeLimit = 0;

    void SteerUpgradeLimit()
    {
        auto& written = g_writtenUpgradeLimit;
        auto& game = g_gameUpgradeLimit;
        static bool steering = false;            // planner thread only
        static std::uint64_t lastPressureMs = 0;  // planner thread only
        if (!g_steerUpgradeLimit || !g_nativeUpgradeLimit || !g_nativeTextureBytes) return;
        const std::uint64_t now = *g_nativeUpgradeLimit;
        // The game writes its limit at device creation: a value this plugin
        // did not write is the game's own.
        if (now != written) game = now;
        const auto budget = dtl::budget::Current();
        const bool tight = budget.mode == dtl::Mode::Tight || budget.mode == dtl::Mode::Over;
        const auto nowMs = SteadyMs();
        if (tight) lastPressureMs = nowMs;
        const bool pressure = NativeLimits::KeepSteering(tight, nowMs, lastPressureMs, dtl::GetSettings().refillCalmMs);
        const std::uint64_t textures = *g_nativeTextureBytes;
        // [Budget] SteerToTarget: the game's own raises may fill only the room
        // under the target, at all times; by default only under pressure and up
        // to the line. In the heaviest n28 setup shipped's usage climbed from
        // 5.8 to 6.74 GB while turning, game raises filling up to the line.
        const auto cap = g_steerToTarget && budget.target ? budget.target : budget.line;
        const bool active = pressure || g_steerToTarget;
        const auto limit = NativeLimits::UpgradeLimit(game, textures, cap, budget.usage, active);
        if (limit != now) {
            *g_nativeUpgradeLimit = limit;
            g_upgradeLimitWrites.fetch_add(1, std::memory_order_relaxed);
        }
        written = limit;
        if (active != steering) {
            steering = active;
            if (active) logger::info("Native upgrade limit {} MB: textures {} MB plus {} MB under the {} (game's own {} MB)",
                limit >> 20, textures >> 20, (cap > budget.usage ? cap - budget.usage : 0) >> 20,
                cap == budget.line ? "line" : "target", game >> 20);
            else logger::info("Native upgrade limit back to the game's own {} MB", game >> 20);
        }
    }

    // [Smoothing] UpgradeHoldSpeed, from the camera's movement. Planner
    // thread only.
    void UpdateUpgradeHold()
    {
        static dtl::SpeedHold speed;  // planner thread only
        const auto limit = dtl::GetSettings().upgradeHoldSpeed;
        if (!limit || Passthrough()) return;
        // Only once the game's own texture pass has measured an object: on its
        // first frame the camera may not exist yet, and reading it then could
        // stop planning on the very first frame.
        if (g_worldStartMs.load(std::memory_order_relaxed) == 0) return;
        const auto nowMs = SteadyMs();
        RE::NiPoint3 eye{};
        const bool hold = ReadPublishedEye(eye, nowMs, 2000) ?
            speed.Update(eye.x, eye.y, eye.z, nowMs, limit) :
            (speed.Reset(), false);
        if (hold != g_upgradeHold.load(std::memory_order_relaxed)) {
            g_upgradeHold.store(hold, std::memory_order_relaxed);
            if (hold) {
                g_upgradeHolds.fetch_add(1, std::memory_order_relaxed);
                logger::debug("Raises held: camera at {:.0f} units/s (limit {})", speed.Speed(), limit);
            } else {
                logger::debug("Raises resume");
            }
        }
    }

    // The step PlanFrame is in, so a failure report and the frame hook's stall
    // report can say where planning stopped. Written on planner thread, read by FramePump::Watch.
    std::atomic<const char*> g_planStep{ "none" };

    void PlanFrame(std::uint64_t frame)
    {
        const auto started = std::chrono::steady_clock::now();
        g_frames.store(frame, std::memory_order_relaxed);
        g_planStep.store("synthetic pressure", std::memory_order_relaxed);
        UpdateSyntheticPressure();
        g_planStep.store("upgrade limit", std::memory_order_relaxed);
        SteerUpgradeLimit();
        g_planStep.store("upgrade hold", std::memory_order_relaxed);
        UpdateUpgradeHold();
        static auto lastBegin = std::chrono::steady_clock::time_point{};  // planner thread only
        static std::vector<dtl::PlanEntry> cycleEntries;                  // planner thread only
        static std::vector<dtl::PlanEntry> actionableEntries;             // planner thread only
        const bool idle = g_session.Done() || g_session.Stage() == dtl::PlanStage::Idle;
        // With room to spare, a new snapshot a few times a second is plenty;
        // tight or over, every frame as the source does.
        if (idle && !dtl::budget::CycleDue(lastBegin)) {
            // Nothing to plan this frame.
        } else if (idle) {
            lastBegin = started;
            g_planStep.store("snapshot", std::memory_order_relaxed);
            SnapshotEntries(cycleEntries);
            const auto& settings = dtl::GetSettings();
            std::span<const dtl::PlanEntry> planSpan = cycleEntries;
            if (settings.pressureOnly && !settings.dryRun && !g_meshInstalled &&
                dtl::budget::CurrentMode() == dtl::Mode::Room) {
                // In PressureOnly + Mode::Room, entries with (pending || current == minLevel) can
                // never upgrade, degrade, balance, or count toward refill/upgradesHeld. Filtering
                // before BeginPlan cuts sorting & scanning work by 20x-100x in calm gameplay.
                actionableEntries.clear();
                for (const auto& entry : cycleEntries)
                    if (!entry.pending && entry.current != entry.minLevel) actionableEntries.push_back(entry);
                planSpan = actionableEntries;
            }
            g_planStep.store("mesh gather", std::memory_order_relaxed);
            const auto meshes = g_meshInstalled ? Fo4Mesh::Gather(g_round.load(std::memory_order_relaxed)) :
                std::vector<dtl::PlanEntry>{};
            // Mesh requests accepted by this cycle spend inside the shared
            // planner. Pending work from earlier cycles is not carry-in work.
            g_planStep.store("begin plan", std::memory_order_relaxed);
            dtl::budget::BeginPlan(g_session, planSpan, g_ledger.Snapshot(), 0, meshes);
            // Use the session's effective mode (Unlimited under DryRun) so DryRun preserves FollowsGame.
            g_mode.store(static_cast<std::uint8_t>(g_session.Result().mode), std::memory_order_relaxed);
            // Build g_cycleDemand only for entries retained by the session (0-50 in calm Room vs 4000+).
            g_cycleDemand.clear();
            const auto activeEntries = g_session.Entries();
            if (!activeEntries.empty()) {
                g_cycleDemand.reserve(activeEntries.size());
                const bool byDistance = settings.unseen == static_cast<std::uint32_t>(dtl::Unseen::ByDistance);
                for (const auto& entry : activeEntries)
                    g_cycleDemand.emplace_back(entry.key, RequestDemand::Snapshot{ entry.seen || byDistance,
                        entry.wanted, entry.priority });
                std::ranges::sort(g_cycleDemand, [](const auto& a, const auto& b) { return a.first < b.first; });
            }
            // Gather is a frame barrier in the source job graph. Do not run
            // multiple complete gather/plan cycles within one renderer frame.
        } else {
            g_planStep.store("step plan", std::memory_order_relaxed);
            const bool done = dtl::budget::StepPlan(g_session, &AcceptRequest, nullptr,
                g_meshInstalled ? &Fo4Mesh::Accept : nullptr, nullptr);
            if (done) {
                g_planStep.store("record plan", std::memory_order_relaxed);
                dtl::budget::RecordPlan(g_session.Result());
                g_cycles.fetch_add(1, std::memory_order_relaxed);
                if (g_timeline) {
                    const auto& result = g_session.Result();
                    g_planHeld.store(result.upgradesHeld, std::memory_order_relaxed);
                    g_planAccepted.store(result.acceptedRequests, std::memory_order_relaxed);
                    g_planStale.store(result.staleRequests, std::memory_order_relaxed);
                }
            }
        }
        const auto micros = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started).count());
        auto peak = g_peakPlanMicroseconds.load(std::memory_order_relaxed);
        while (peak < micros && !g_peakPlanMicroseconds.compare_exchange_weak(peak, micros)) {}
    }

    // The timeline summary once a second, on a thread of its own: it walks every
    // shard and logs, and the frame may wait on the planner job (g_presentWaits).
    // LogSummary is already called from the main thread at saves and loads.
    void TimelineLogger()
    {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            Lod::LogSummary();
        }
    }

    // The planner stopped: give every texture back to the game, as without
    // the plugin. Terminal forward-only passthrough (never undone by SetActive),
    // nothing loads at the lowest level any more, raises are no longer held,
    // and a native upgrade limit this plugin steered returns to the game's.
    // Planner thread only.
    void FailSafe()
    {
        g_failedSafe.store(true, std::memory_order_release);
        g_passthrough.store(kFailedSafePassthrough, std::memory_order_release);
        g_mode.store(static_cast<std::uint8_t>(dtl::Mode::Unlimited), std::memory_order_relaxed);
        g_upgradeHold.store(false, std::memory_order_relaxed);
        g_planVersion.fetch_add(1, std::memory_order_release);
        if (g_nativeUpgradeLimit && g_writtenUpgradeLimit && *g_nativeUpgradeLimit == g_writtenUpgradeLimit)
            *g_nativeUpgradeLimit = g_gameUpgradeLimit;
    }

    // Fast lock-free hints so Present skips double g_jobLock and redundant worker wakeups
    // during idle Mode::Room frames (wakes at 20 Hz while idle in Room, every frame in Tight/Over or active stage).
    std::atomic<bool> g_workerIdle{ true };
    std::atomic<bool> g_sessionActive{ false };

    void StarfieldWorker()
    {
        FaultReport::TranslateOnThisThread();
        bool healthy = true;
        for (;;) {
            std::uint64_t frame;
            {
                std::unique_lock lock(g_jobLock);
                g_jobWake.wait(lock, [] { return g_pendingFrame != g_completedFrame; });
                frame = g_pendingFrame;
            }
            if (healthy) {
                std::string failure;
                try { PlanFrame(frame); }
                catch (const std::exception& e) {
                    // Out of memory may fail the report too; short strings need no allocation.
                    try { failure = std::format("{}: {}", typeid(e).name(), e.what()); } catch (...) { failure = "std::exception"; }
                }
                catch (...) { failure = "not a std::exception"; }
                if (!failure.empty()) {
                    healthy = false;
                    try { FailSafe(); } catch (...) {}
                    logger::error("Texture planning stopped after an unexpected worker failure at frame {} in {} ({}); "
                                  "the game decides every texture now", frame, g_planStep.load(std::memory_order_relaxed), failure);
                }
            }
            const bool active = healthy && !g_session.Done() && g_session.Stage() != dtl::PlanStage::Idle;
            g_sessionActive.store(active, std::memory_order_release);
            // Diagnostic drain performs no GPU work and holds no adapter,
            // renderer, allocator or worker coordination lock here.
            Fo4Mesh::Lifetime::Diagnostics::PollLog();
            {
                std::scoped_lock lock(g_jobLock);
                g_completedFrame = frame;
            }
            g_workerIdle.store(true, std::memory_order_release);
            g_jobDone.notify_one();
        }
    }

    // The source waits for the previous frame's planning job here; so do the
    // exact comparison mode and the experimental GPU and mesh paths, which
    // were validated with it. Otherwise Present never waits on the planner:
    // a frame it is still busy with is simply not handed another one.
    bool g_presentWaits = true;
    std::atomic<std::uint64_t> g_framesSkipped{ 0 };

    // Every arm, timeline or not: cumulative renderer frames, native texture
    // rounds and newly batched textures, for rates between arms.
    void LogRates(std::uint64_t frame)
    {
        static std::uint64_t nextMs = 0;  // renderer thread only
        const auto nowMs = SteadyMs();
        if (nowMs < nextMs) return;
        nextMs = nowMs + 10000;
        g_presentThread.store(ThreadTag(), std::memory_order_relaxed);
        // Cumulative per thread: tag:milliseconds:outermost calls.
        std::string stage;
        for (const auto& slot : g_stageThreads) {
            const auto tag = slot.tag.load(std::memory_order_relaxed);
            if (!tag) continue;
            stage += std::format("{}{}:{}:{}", stage.empty() ? "" : ",", tag,
                slot.nanoseconds.load(std::memory_order_relaxed) / 1000000, slot.calls.load(std::memory_order_relaxed));
        }
        logger::info("[lod-rate] frames={} rounds={} batchAdds={} passthrough={} legacyPending={} presentThread={} "
                     "roundThread={} throttledFrames={} minRoundMs={} stage={}", frame,
            g_round.load(std::memory_order_relaxed), TotalBatchAdds(), Passthrough(),
            g_legacyPending ? 1 : 0, g_presentThread.load(std::memory_order_relaxed),
            g_roundThread.load(std::memory_order_relaxed), g_throttledFrames.load(std::memory_order_relaxed),
            g_minRoundMs, stage.empty() ? "none" : stage);
        LogLoadCap();
    }

    // Switched off: the game gets its own upgrade limit back where this plugin
    // steered it. Only once the planner has stopped writing it: the Starfield
    // frame after the last job, the Pixels planner on its own thread.
    void ReleaseUpgradeLimit()
    {
        const bool steered = g_nativeUpgradeLimit && g_writtenUpgradeLimit &&
            *g_nativeUpgradeLimit == g_writtenUpgradeLimit;
        if (steered) *g_nativeUpgradeLimit = g_gameUpgradeLimit;
        g_writtenUpgradeLimit = 0;
        g_upgradeHold.store(false, std::memory_order_relaxed);
        g_session.Reset();
        g_sessionActive.store(false, std::memory_order_release);
        g_cycleDemand.clear();
        g_mode.store(static_cast<std::uint8_t>(dtl::Mode::Unlimited), std::memory_order_relaxed);
        g_planVersion.fetch_add(1, std::memory_order_release);
        if (steered) logger::info("Native upgrade limit back to the game's own {} MB (mod off)", g_gameUpgradeLimit >> 20);
    }

    // Resolve PlayerCharacter::singleton once via exact Address Library lookup (never
    // CommonLib's lower_bound) so AE 1.11+ and VR 1.2.72 resolve safely.
    std::uintptr_t ResolvePlayerSingletonSlot()
    {
        static std::once_flag once;
        static std::uintptr_t slot = 0;
        std::call_once(once, [] {
            slot = Addr::Resolve(Addr::PlayerCharacterSingleton);
            if (!slot && REL::Module::IsNG() && REL::Module::get().version() < REL::Version{ 1, 11, 0, 0 }) {
                slot = Addr::Resolve(Addr::Location{ 0, 2698073, 0 });
            }
            if (!slot) {
                logger::warn("Disable in interiors: PlayerCharacter singleton unavailable on this runtime");
            }
        });
        return slot;
    }

    // SEH-guarded read of player's current cell interior flag (no C++ destructors in frame).
    bool ReadPlayerInInterior(std::uintptr_t a_slot) noexcept
    {
        if (!a_slot) return false;
        __try {
            const auto* player = *reinterpret_cast<const RE::PlayerCharacter* const*>(a_slot);
            if (!player) return false;
            const auto* cell = player->parentCell;
            return cell && cell->IsInterior();
        } __except (1) {
            return false;
        }
    }

    void UpdateInteriorPause(std::uint64_t frame)
    {
        if (!g_disableInInteriors.load(std::memory_order_relaxed)) {
            if (g_inInterior.exchange(false, std::memory_order_acq_rel)) {
                g_planVersion.fetch_add(1, std::memory_order_release);
            }
            return;
        }
        if (frame != 1 && (frame & 15u) != 0) return;
        const bool nowInterior = ReadPlayerInInterior(ResolvePlayerSingletonSlot());
        const bool wasInterior = g_inInterior.exchange(nowInterior, std::memory_order_acq_rel);
        if (nowInterior != wasInterior) {
            g_planVersion.fetch_add(1, std::memory_order_release);
            if (nowInterior) {
                g_releaseLimit.store(true, std::memory_order_release);
                logger::info("Entered interior cell: Texture LOD paused");
            } else {
                logger::info("Left interior cell: Texture LOD resumed");
            }
        }
    }

    void OnFrame(std::uint64_t frame)
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        FramePump::Step("texture planner: rate log");
        if (frame == 1 || (frame & 31u) == 0) LogRates(frame);
        UpdateInteriorPause(frame);
        // Hooks only: no planning, no video memory sampling.
        if (Passthrough() == 2) {
            // Switched off: once the planner's last job is done, the game gets its own upgrade limit back.
            if (g_releaseLimit.exchange(false, std::memory_order_acq_rel)) {
                FramePump::Step("texture planner: last job before mod off");
                std::unique_lock lock(g_jobLock);
                g_jobDone.wait(lock, [] { return g_completedFrame == g_pendingFrame; });
                ReleaseUpgradeLimit();
            }
            return;
        }
        bool busy = false;
        if (g_presentWaits) {
            FramePump::Step("texture planner: job lock");
            std::unique_lock lock(g_jobLock);
            g_jobDone.wait(lock, [] { return g_completedFrame == g_pendingFrame; });
        } else {
            busy = !g_workerIdle.load(std::memory_order_acquire);
        }
        FramePump::Step("texture planner: feedback");
        if (g_meshInstalled) Fo4Mesh::OnPresent(frame);
        TextureFeedback::OnFrame(frame);
        GpuGather::SetFrame(frame);
        // A kernel call: it can wait while Windows moves video memory.
        FramePump::Step("texture planner: video memory reading");
        dtl::budget::OnFrame(frame);
        FramePump::Step("texture planner: wake");
        if (busy) {
            g_framesSkipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // In non-blocking Room mode with an idle session, wake the worker at 20 Hz (50 ms)
        // for SteerUpgradeLimit/UpdateUpgradeHold/CycleDue instead of 60-1440 Hz; wake
        // immediately on any Tight/Over transition or active planning stage.
        if (!g_presentWaits && !g_sessionActive.load(std::memory_order_acquire) &&
            dtl::budget::CurrentMode() == dtl::Mode::Room) {
            static std::uint64_t s_lastRoomWakeMs = 0;  // renderer thread only
            const auto nowMs = SteadyMs();
            if (s_lastRoomWakeMs && nowMs >= s_lastRoomWakeMs && nowMs - s_lastRoomWakeMs < 50) return;
            s_lastRoomWakeMs = nowMs;
        }
        g_workerIdle.store(false, std::memory_order_release);
        {
            std::scoped_lock lock(g_jobLock);
            g_pendingFrame = frame;
        }
        g_jobWake.notify_one();
    }

    void ObserveDraw(const GpuGather::Draw& observed)
    {
        auto draw = observed;
        if (g_meshObservations) Fo4Mesh::Observe(draw, g_round.load(std::memory_order_relaxed));
        TextureFeedback::Observe(draw);
    }

    void Planner()
    {
        FaultReport::TranslateOnThisThread();
        const bool timeline = dtl::GetSettings().timeline;
        auto nextTimeline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        for (;;) {
            std::this_thread::sleep_for(kPlanEvery);
            try {
                // Switched off: no steering, and the game's own limit back once.
                if (Passthrough() == 2) {
                    if (g_releaseLimit.exchange(false, std::memory_order_acq_rel)) ReleaseUpgradeLimit();
                    continue;
                }
                SteerUpgradeLimit();
                UpdateUpgradeHold();
                Plan();
            } catch (const std::exception& e) {
                try { FailSafe(); } catch (...) {}
                logger::error("Texture planning stopped after an unexpected planner failure ({}: {}); the game decides every texture now",
                    typeid(e).name(), e.what());
                return;
            } catch (...) {
                try { FailSafe(); } catch (...) {}
                logger::error("Texture planning stopped after an unexpected planner failure; the game decides every texture now");
                return;
            }
            if (timeline && std::chrono::steady_clock::now() >= nextTimeline) {
                // Plan has released every shard lock before taking a snapshot.
                Lod::LogSummary();
                nextTimeline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            }
        }
    }

    // ── Finding the calls ────────────────────────────────────────────────────

    bool IsCall(std::uintptr_t a_at) { return *reinterpret_cast<const std::uint8_t*>(a_at) == 0xE8; }

    std::uintptr_t CallTarget(std::uintptr_t a_at)
    {
        const auto relative = *reinterpret_cast<const std::int32_t*>(a_at + 1);
        return static_cast<std::uintptr_t>(static_cast<std::intptr_t>(a_at + 5) + relative);
    }

    // Every direct call to a_function in the game's code. Matching the exact
    // target makes a false hit from stray bytes vanishingly unlikely, and the
    // counts are checked below.
    std::vector<std::uintptr_t> CallsTo(std::uintptr_t a_function)
    {
        const auto text = REL::Module::get().segment(REL::Segment::text);
        const auto begin = text.address();
        const auto end = begin + text.size();

        std::vector<std::uintptr_t> sites;
        for (auto at = begin; at + 5 <= end; ++at) {
            if (IsCall(at) && CallTarget(at) == a_function) {
                sites.push_back(at);
            }
        }
        return sites;
    }

    bool Within(std::uintptr_t a_at, std::uintptr_t a_function, std::size_t a_size)
    {
        return a_at >= a_function && a_at < a_function + a_size;
    }

    // The first call inside a function, which in both update passes is the
    // one for the object itself; the later ones are for room bounds.
    std::optional<std::uintptr_t> FirstWithin(const std::vector<std::uintptr_t>& a_sites, std::uintptr_t a_function,
        std::size_t a_size)
    {
        for (const auto site : a_sites) {  // ascending
            if (Within(site, a_function, a_size)) {
                return site;
            }
        }
        return std::nullopt;
    }

    // The synchronous virtual call directly after the object's level call:
    // FF 90 A8 01 00 00 = call [rax + 0x1A8], or +0x1B0 on VR.
    // Validate before any patch.
    std::optional<std::uintptr_t> TextureVisitAfter(std::optional<std::uintptr_t> a_level)
    {
        if (!a_level) {
            return std::nullopt;
        }
        const std::uint8_t call[]{ 0xFF, 0x90,
            static_cast<std::uint8_t>(Addr::ForEachTextureSlot() * 8), 0x01, 0x00, 0x00 };
        for (auto at = *a_level + 5; at < *a_level + 40; ++at) {
            if (std::memcmp(reinterpret_cast<const void*>(at), call, sizeof(call)) == 0) {
                return at;
            }
        }
        return std::nullopt;
    }

    std::size_t FunctorPrologueSize(std::uintptr_t function)
    {
        // Complete, RIP-independent pushes, verified against OG/NG/AE/VR.
        constexpr std::uint8_t classic[]{ 0x40, 0x53, 0x55, 0x41, 0x56 };
        constexpr std::uint8_t modern[]{ 0x40, 0x53, 0x41, 0x56, 0x41, 0x57 };
        const auto bytes = REL::Module::IsNG() ? std::span<const std::uint8_t>(modern) : std::span<const std::uint8_t>(classic);
        return std::memcmp(reinterpret_cast<const void*>(function), bytes.data(), bytes.size()) == 0 ? bytes.size() : 0;
    }

    void InstallFunctor(std::uintptr_t function, std::size_t size)
    {
        auto& trampoline = F4SE::GetTrampoline();
        auto* resume = static_cast<std::uint8_t*>(trampoline.allocate(size + 14));
        std::memcpy(resume, reinterpret_cast<const void*>(function), size);
        constexpr std::uint8_t jump[]{ 0xFF, 0x25, 0, 0, 0, 0 };
        std::memcpy(resume + size, jump, sizeof(jump));
        const auto next = function + size;
        std::memcpy(resume + size + 6, &next, sizeof(next));
        g_textureFunctor = reinterpret_cast<TextureFunctor_t>(resume);
        REX::W32::FlushInstructionCache(REX::W32::GetCurrentProcess(), resume, size + 14);
        if (size == 6) trampoline.write_branch<6>(function, Hook_TextureFunctor);
        else trampoline.write_branch<5>(function, Hook_TextureFunctor);
    }

    // Timeline only, every few seconds: how much is held below the game's own
    // level and why, the refill gate, the most visible held textures, and any
    // texture named like the validated scene's barrel. Nothing plans from it.
    void LogHolds()
    {
        struct Row
        {
            std::uint16_t      width, height;
            std::uint8_t       mips, format, current, planned, lowest, floor0, floor1;
            bool               held;
            Tracked::Diagnosis diagnosis;
        };
        constexpr std::size_t kBarrels = 12, kHeld = 16;
        std::vector<Row> barrels, held;
        std::uint64_t belowFloor = 0, belowFloorBytes = 0, pending = 0, overSeenCap = 0, awaitingRefill = 0;
        std::uint64_t belowObject = 0, belowObjectBytes = 0, undiagnosed = 0;
        for (auto& shard : g_shards) {
            std::scoped_lock lock(shard.lock);
            shard.textures.for_each([&](const void*, const Tracked& tracked) {
                if (!tracked.diagnosis || !tracked.diagnosis->snapshotted ||
                    tracked.diagnosis->minLevel == kNotPlanned) {
                    ++undiagnosed;
                    return;
                }
                const auto& diagnosis = *tracked.diagnosis;
                const auto current = tracked.current;
                const bool underFloor = current > diagnosis.minLevel && current < tracked.mips;
                const bool underObject = current > diagnosis.objectLevel && current < tracked.mips;
                if (underFloor) {
                    ++belowFloor;
                    belowFloorBytes += TextureFormat::ChainBytes(tracked.format, tracked.width, tracked.height,
                        diagnosis.minLevel, current - diagnosis.minLevel);
                    if (diagnosis.pending) ++pending;
                    else if (current > diagnosis.seenCap) ++overSeenCap;
                    else ++awaitingRefill;
                }
                if (underObject) {
                    ++belowObject;
                    belowObjectBytes += TextureFormat::ChainBytes(tracked.format, tracked.width, tracked.height,
                        diagnosis.objectLevel, current - diagnosis.objectLevel);
                }
                if (!diagnosis.barrel && !underFloor && !underObject) return;
                (diagnosis.barrel ? barrels : held).push_back(Row{ tracked.width, tracked.height, tracked.mips,
                    tracked.format, current, tracked.planned, tracked.lowest, tracked.floor[0], tracked.floor[1],
                    tracked.held, diagnosis });
            });
        }
        const auto byPixels = [](const Row& a, const Row& b) { return a.diagnosis.pixels > b.diagnosis.pixels; };
        std::ranges::sort(barrels, byPixels);
        std::ranges::sort(held, byPixels);
        if (barrels.size() > kBarrels) barrels.resize(kBarrels);
        if (held.size() > kHeld) held.resize(kHeld);

        const auto refill = dtl::budget::LastRefill();
        logger::info("[lod-refill] considered={} quiet={} refilling={} refillMB={} sinceLoadMs={} sincePressureMs={} "
                     "sharedRiseMB={} spentMB={} targetMB={} planHeld={} planAccepted={} planStale={} "
                     "belowFloor={} belowFloorMB={} pending={} overSeenCap={} awaitingRefill={} "
                     "belowObjectLevel={} belowObjectMB={} undiagnosed={}",
            refill.considered, refill.quiet, refill.refilling, refill.refillBytes >> 20, refill.sinceLoadMs,
            refill.sincePressureMs, refill.sharedRise >> 20, refill.spent >> 20, refill.target >> 20,
            g_planHeld.load(), g_planAccepted.load(), g_planStale.load(), belowFloor, belowFloorBytes >> 20, pending,
            overSeenCap, awaitingRefill, belowObject, belowObjectBytes >> 20, undiagnosed);
        const auto log = [](std::string_view tag, const Row& row) {
            const auto& d = row.diagnosis;
            logger::info("[lod-hold] tag={} name={} size={}x{} mips={} format={} current={} planned={} held={} floor={}/{} "
                         "minLevel={} seenCap={} rankLevel={} lowest={} pending={} nativeRequests={} stateFlags={:#x} "
                         "ownerFlags={:#x} ownerDesired={} visitBase={} visitBias={} visitSuppress={} visitDirect={} "
                         "objectLevel={} visitFloor={} answer={} pixels={:.0f} priority={:.4f}",
                tag, d.name, row.width, row.height, row.mips, row.format, row.current, row.planned, row.held, row.floor0,
                row.floor1, d.minLevel, d.seenCap, d.rankLevel, row.lowest, d.pending, d.nativeRequests, d.stateFlags,
                d.ownerFlags, d.ownerDesired, d.visit.base, d.visit.bias, d.visit.suppress, d.visit.direct,
                d.objectLevel, d.visitFloor, d.answer, d.pixels, d.priority);
        };
        for (const auto& row : barrels) log("barrel", row);
        for (const auto& row : held) log("held", row);
    }
}

namespace
{
    // [LOD] LoadTimeCap (default on; 0 for test arms): hooks the calls to the two upgrade functions. A few calls
    // each on every runtime checked; anything else means different code, and the cap then applies after the load,
    // as before.
    void InstallLoadCap()
    {
        if (PluginIni::Read("LOD", "LoadTimeCap", 1) == 0) {
            logger::info("Load-time size cap off ([LOD] LoadTimeCap=0)");
            return;
        }
        if (TextureShrink::OtherSizeCapActive()) {
            logger::info("FO4 Texture Downscaler is active: it caps texture sizes as they load, and this plugin's size "
                         "limit applies after loading only");
            return;
        }
        const bool collapseSolid = PluginIni::Read("General", "CollapseSolidTextures", 1) != 0 && !Passthrough();
        TextureShrink::SetCollapseSolid(collapseSolid);
        logger::info("Solid-color texture collapsing {}", collapseSolid ? "on" : "off");
        // Textures created smaller (Texture Downscaler's way), then upgrades held at the limit: each on its own.
        TextureShrink::Install(&ShrinkRules);
        const auto upgrade = Addr::Resolve(Addr::TextureUpgrade);
        const auto streaming = Addr::Resolve(Addr::StreamingTextureUpgrade);
        if (!upgrade || !streaming) {
            logger::warn("Load-time size cap: no verified addresses for this runtime; the size limit applies after loading");
            return;
        }
        const auto upgradeCalls = CallsTo(upgrade);
        const auto streamingCalls = CallsTo(streaming);
        if (upgradeCalls.empty() || upgradeCalls.size() > 4 || streamingCalls.empty() || streamingCalls.size() > 4) {
            logger::warn("Load-time size cap: unexpected code ({} and {} upgrade calls); the size limit applies after loading",
                upgradeCalls.size(), streamingCalls.size());
            return;
        }
        g_textureUpgrade = reinterpret_cast<TextureUpgrade_t>(upgrade);
        g_streamingTextureUpgrade = reinterpret_cast<StreamingTextureUpgrade_t>(streaming);
        auto& trampoline = F4SE::GetTrampoline();
        for (const auto site : upgradeCalls) trampoline.write_call<5>(site, Hook_TextureUpgrade);
        for (const auto site : streamingCalls) trampoline.write_call<5>(site, Hook_StreamingTextureUpgrade);
        g_loadCapOn.store(true, std::memory_order_relaxed);
        logger::info("Load-time size cap installed: {} loose and {} archive upgrade calls", upgradeCalls.size(),
            streamingCalls.size());
    }
}

namespace Lod
{
    bool Install()
    {
        if (g_installed.load()) {
            return true;
        }

        const auto getDesired = Addr::Resolve(Addr::GetDesiredDegradeLevel);
        const auto getTextureMax = Addr::Resolve(Addr::GetTextureMaxDegradeLevel);
        const auto updateRec = Addr::Resolve(Addr::UpdateRec);
        const auto updateAlwaysRender = Addr::Resolve(Addr::UpdateAlwaysRender);
        const auto textureFunctor = Addr::Resolve(Addr::TextureFunctor);
        const auto startRound = Addr::Resolve(Addr::StartTextureRound);
        g_worldRootCamera = reinterpret_cast<WorldRootCamera_t>(Addr::Resolve(Addr::WorldRootCamera));
        g_nativeTextureBytes = reinterpret_cast<const volatile std::uint64_t*>(Addr::Resolve(Addr::NativeTextureBytes));
        g_nativeUpgradeLimit = reinterpret_cast<volatile std::uint64_t*>(Addr::Resolve(Addr::NativeTextureUpgradeLimit));
        g_screenHeight = Addr::Resolve(Addr::GraphicsState);
        if (g_screenHeight) {
            g_screenHeight += Addr::kScreenHeightOffset;
        }

        if (!getDesired || !getTextureMax || !updateRec || !updateAlwaysRender || !textureFunctor ||
            !startRound || !g_worldRootCamera) {
            logger::error("Engine addresses missing for this runtime, texture LOD stays the game's own");
            return false;
        }

        const bool starfield = dtl::GetSettings().policy == static_cast<std::uint32_t>(dtl::DetailPolicy::Starfield);
        {
            const auto& settings = dtl::GetSettings();
            g_qualityGuard = starfield && settings.QualityGuard();
            g_timeline = settings.timeline;
            g_exact = settings.starfieldExact;
            g_nearDistance = static_cast<float>(settings.nearDistance);
            g_presentWaits = g_exact || settings.gpuFeedback;
            g_passthrough.store(settings.passthrough, std::memory_order_relaxed);
            g_configuredPassthrough = settings.passthrough;
            g_legacyPending = settings.legacyPending;
            // The limit follows the budget's readings, and a dry run applies
            // no limits. Neither runs in the test arms that leave the game
            // its own answers.
            g_steerUpgradeLimit = settings.steerUpgradeLimit && settings.budget && !settings.dryRun && !Passthrough();
            g_steerToTarget = g_steerUpgradeLimit && PluginIni::Read("Budget", "SteerToTarget", 0) != 0;
            if (g_steerToTarget) logger::info("Native upgrade limit steers to the target, not the line");
            g_caps = settings.maxSize.Any() && !Passthrough();
            g_noLowerRadius.store(Passthrough() ? 0 : settings.noLowerRadius, std::memory_order_relaxed);
            g_changeRate.Configure(Passthrough() ? 0 : settings.maxChangesPerSecond);
            // [Exceptions] Paths: comma-separated pieces of texture paths, matched case-insensitively.
            std::string patterns = PluginIni::ReadString("Exceptions", "Paths", kDefaultExceptions);
            for (std::size_t at = 0; at <= patterns.size();) {
                const auto end = std::min(patterns.find(',', at), patterns.size());
                std::string pattern = patterns.substr(at, end - at);
                std::erase_if(pattern, [](unsigned char c) { return std::isspace(c) != 0; });
                std::ranges::transform(pattern, pattern.begin(), [](unsigned char c) {
                    return c == '/' ? '\\' : static_cast<char>(std::tolower(c));
                });
                if (!pattern.empty()) g_exceptionPatterns.push_back(std::move(pattern));
                at = end + 1;
            }
            g_exceptions.store(!Passthrough() && PluginIni::Read("General", "Exceptions", 1) != 0,
                std::memory_order_relaxed);
        }
        const auto version = REL::Module::get().version();
        const bool level4Proven = version == REL::Version{ 1, 10, 163, 0 } ||
            version == REL::Version{ 1, 10, 984, 0 } || version == REL::Version{ 1, 11, 240, 0 } ||
            version == REL::Version{ 1, 2, 72, 0 };
        g_sourceMaxLevel = level4Proven ? kSourceMaxLevel : kEngineMaxLevel;
        logger::info("Native texture target capacity: source={} legacy={} per-texture mip/dimension/BC-alignment guard=true",
            g_sourceMaxLevel, kEngineMaxLevel);
        if (starfield && !Addr::RendererDataSlot()) return false;

        const auto desiredCalls = CallsTo(getDesired);
        const auto updateCalls = CallsTo(updateRec);
        const auto roundCalls = CallsTo(startRound);
        const auto textureCalls = [&] {
            std::vector<std::uintptr_t> inside;
            for (const auto site : CallsTo(getTextureMax)) {
                if (Within(site, textureFunctor, Addr::kTextureFunctorSize)) {
                    inside.push_back(site);
                }
            }
            return inside;
        }();

        const auto objectInRec = FirstWithin(desiredCalls, updateRec, Addr::kUpdateRecSize);
        const auto objectInPass = FirstWithin(desiredCalls, updateAlwaysRender, Addr::kUpdateAlwaysRenderSize);
        const auto visitInRec = TextureVisitAfter(objectInRec);
        const auto visitInPass = TextureVisitAfter(objectInPass);
        const auto functorPrologue = FunctorPrologueSize(textureFunctor);

        // 12 and 11 calls on OG and NG, 2 and 1 in the texture functor, about
        // a dozen calls to UpdateRec. Anything far off means different code.
        const bool expected = desiredCalls.size() >= 8 && desiredCalls.size() <= 24 && objectInRec && objectInPass &&
                              !textureCalls.empty() && textureCalls.size() <= 4 && updateCalls.size() >= 3 &&
                              updateCalls.size() <= 48 && visitInRec && visitInPass &&
                              roundCalls.size() >= 1 && roundCalls.size() <= 8 && functorPrologue != 0;
        if (!expected) {
            logger::error("Unexpected code: {} level calls, {} texture calls, {} update calls, object calls {}/{}. "
                          "Texture LOD stays the game's own",
                desiredCalls.size(), textureCalls.size(), updateCalls.size(), objectInRec.has_value(),
                objectInPass.has_value());
            logger::error("Texture visit calls {}/{}, round calls {}", visitInRec.has_value(),
                visitInPass.has_value(), roundCalls.size());
            return false;
        }

        if (!TextureLifecycle::Install(&OnTextureBirth, &OnTextureRetire)) return false;
        if (starfield && (dtl::GetSettings().gpuFeedback || dtl::GetSettings().meshStreaming)) {
            bool needGather = dtl::GetSettings().gpuFeedback;
            if (dtl::GetSettings().meshStreaming) {
                Fo4Mesh::Lifetime::Diagnostics::InitializeFromEnvironment();
                g_meshInstalled = Fo4Mesh::Install();
                if (g_meshInstalled || Fo4Mesh::Inspecting()) {
                    g_meshObservations = true;
                    needGather = true;
                    if (g_meshInstalled) g_presentWaits = true;
                }
            }
            if (needGather && GpuGather::Install(true, &ObserveDraw)) {
                if (dtl::GetSettings().gpuFeedback)
                    TextureFeedback::Install(true, &FeedbackIdentity, &FeedbackDemand);
            }
        }
        // Renderer slot validated before any patches. [Experimental] NoFrameHook, test arm only: no frame ever
        // reaches the planner, as on the players' setups of 2026-11-03 where another program presents the image.
        if (starfield && PluginIni::Read("Experimental", "NoFrameHook", 0) == 0) FramePump::Start(&OnFrame);
        else if (starfield) logger::info("Experimental NoFrameHook: the frame hook stays off (test arm)");

        g_getDesiredDegradeLevel = reinterpret_cast<GetDesiredDegradeLevel_t>(getDesired);
        g_getTextureMaxDegradeLevel = reinterpret_cast<GetTextureMaxDegradeLevel_t>(getTextureMax);
        g_updateRec = reinterpret_cast<UpdateRec_t>(updateRec);
        g_startTextureRound = reinterpret_cast<StartTextureRound_t>(startRound);

        // Textures, then the scopes, then the objects that start writing
        // notes, so nothing reads a note before notes are scoped.
        auto& trampoline = F4SE::GetTrampoline();
        InstallFunctor(textureFunctor, functorPrologue);
        trampoline.write_call<6>(*visitInRec, Hook_ForEachTexture);
        trampoline.write_call<6>(*visitInPass, Hook_ForEachTexture);
        for (const auto site : roundCalls) {
            trampoline.write_call<5>(site, Hook_StartTextureRound);
        }
        for (const auto site : textureCalls) {
            trampoline.write_call<5>(site, Hook_TextureLevel);
        }
        for (const auto site : updateCalls) {
            trampoline.write_call<5>(site, Hook_UpdateRec);
        }
        for (const auto site : desiredCalls) {
            const bool object = site == *objectInRec || site == *objectInPass;
            trampoline.write_call<5>(site, object ? Hook_ObjectLevel : Hook_OtherLevel);
        }
        if (const auto minRoundMs = dtl::GetSettings().minRoundMs) InstallRoundThrottle(minRoundMs);

        // One planner only: the Starfield worker, or the Pixels planner on its own thread.
        if (starfield) {
            std::thread(StarfieldWorker).detach();
            if (dtl::GetSettings().timeline) std::thread(TimelineLogger).detach();
        } else {
            std::thread(Planner).detach();
        }

        g_installed.store(true);
        if (starfield) logger::info("Starfield texture planner: angular thresholds, frame-budgeted stages; "
            "native gather uses bounding-sphere proxy, UV uses material banks, constructor distance bias=1. "
            "Native suggestions have no physical-free credit; experimental GPU gather is reported separately");
        logger::info("Texture LOD installed: {} level calls, {} texture calls, {} update calls, {} round calls; "
                     "material UV tiling on, visibility {}",
            desiredCalls.size(), textureCalls.size(), updateCalls.size(), roundCalls.size(),
            REL::Module::IsVR() ? "conservative for VR" : "camera frustum");
        return true;
    }

    // At kPostLoad, once every plugin has loaded: before then another plugin that caps sizes at load cannot be seen.
    void InstallLoadTimeCap()
    {
        static std::once_flag once;
        if (g_installed.load()) std::call_once(once, InstallLoadCap);
    }

    void LogSummary()
    {
        if (!g_installed.load()) {
            return;
        }

        std::size_t   tracked = 0;
        std::size_t   lowered = 0;
        std::uint64_t missing = 0;
        std::array<std::uint64_t, kSourceMaxLevel + 1> levels{};
        std::uint64_t otherLevels = 0, resident = 0;
        for (auto& shard : g_shards) {
            std::scoped_lock lock(shard.lock);
            tracked += shard.textures.size();
            shard.textures.for_each([&](const void*, const Tracked& entry) {
                const auto level = entry.current;
                if (level < levels.size()) {
                    ++levels[level];
                } else {
                    ++otherLevels;
                }
                if (level < entry.mips)
                    resident += TextureFormat::ChainBytes(entry.format, entry.width, entry.height, level, entry.mips - level);
                if (level == 0 || level >= entry.mips) {
                    return;
                }
                ++lowered;
                missing += TextureFormat::ChainBytes(entry.format, entry.width, entry.height, 0, level);
            });
        }

        if (dtl::GetSettings().timeline) {
            if (g_meshObservations) Fo4Mesh::LogSummary();
            const auto accounting = g_ledger.Snapshot();
            const auto feedback = TextureFeedback::Statistics();
            const auto gather = GpuGather::Statistics();
            logger::info("[lod-tl] backend=FO4 observationRound={} objectsMeasured={} textureAnswers={} "
                         "tracked={} lowered={} levels0={} levels1={} levels2={} levels3={} levels4={} otherLevels={} "
                         "estimatedMissingMipBytes={} observedLowerings={} observedRestores={} "
                         "policy={} rendererFrame={} plannerCycles={} acceptedSuggestions={} completedSuggestions={} "
                         "timedOutSuggestions={} pendingSuggestions={} requestedDecreaseBytes={} requestedIncreaseBytes={} "
                         "releasedAwaitingDestructionBytes={} peakPlanMicroseconds={} nativeBirths={} nativeRetirements={} "
                         "staleDemandSuggestions={} nativeTextureBytes={} nativeUpgradeLimitBytes={} nativeCountersKnown={} "
                         "gpuFeedbackEnabled={} gpuFeedbackReady={} gpuSubmitted={} gpuCompleted={} gpuExpired={} "
                         "gpuRejected={} gpuFailures={} gpuDemands={} gpuBytes={} gpuDroppedDraws={} "
                         "aabbUploads={} aabbCaptured={} aabbDraws={} aabbOtherView={} aabbMissing={} "
                         "gatherCameraCalls={} gatherMainCameras={} gatherRejectedCameras={} gatherInvalidCameras={} "
                         "gatherLightingCalls={} gatherDrawCalls={} gatherMissingView={} gatherStaleView={} "
                         "gatherNullPass={} gatherShaderSkinned={} gatherShaderTechnique={} gatherNullGeometry={} "
                         "gatherGeometryType={} gatherGeometrySkinned={} gatherMissingShape={} gatherMissingBuffer={} "
                         "gatherDescriptorMismatch={} gatherInvalidTransform={} gatherNullProperty={} gatherCallbackFailures={} "
                         "gatherCachedCalls={} gatherCachedPasses={} gatherInvalidCachedLists={} gatherImmediateCalls={} "
                         "gatherShaderType={} gatherMaterialType={} gatherDeformation={} "
                         "inheritedRoomObservations={} scopedNativeVisitors={} presentFramesSkipped={} qualityGuard={} "
                         "upgradeLimitWrites={} measuredKeepFreeBytes={} nearVisits={} upgradeHolds={} upgradeHold={}",
                g_round.load(std::memory_order_relaxed), g_objectsMeasured.load(std::memory_order_relaxed),
                g_texturesAnswered.load(std::memory_order_relaxed), tracked, lowered,
                levels[0], levels[1], levels[2], levels[3], levels[4], otherLevels, missing,
                g_observedLowerings.load(std::memory_order_relaxed),
                g_observedRestores.load(std::memory_order_relaxed), dtl::GetSettings().policy,
                g_frames.load(), g_cycles.load(), g_requests.load(), g_completedRequests.load(),
                g_cancelledRequests.load(), accounting.pendingOperations, accounting.requestedDecreaseBytes,
                accounting.requestedIncreaseBytes, accounting.releasedAwaitingDestructionBytes, g_peakPlanMicroseconds.load(),
                g_births.load(), g_retirements.load(), g_staleDemand.load(),
                g_nativeTextureBytes ? *g_nativeTextureBytes : 0,
                g_nativeUpgradeLimit ? *g_nativeUpgradeLimit : 0,
                g_nativeTextureBytes && g_nativeUpgradeLimit ? 1 : 0,
                feedback.enabled ? 1 : 0, feedback.ready ? 1 : 0, feedback.submitted, feedback.completed,
                feedback.expired, feedback.rejected, feedback.failures, feedback.delivered, feedback.bytes,
                feedback.droppedDraws, gather.uploads, gather.bounds, gather.accepted, gather.otherView, gather.missingBounds,
                gather.cameraCalls, gather.mainCameras, gather.rejectedCameras, gather.invalidCameras,
                gather.lightingCalls, gather.drawCalls, gather.missingView, gather.staleView,
                gather.nullPass, gather.shaderSkinned, gather.shaderTechnique, gather.nullGeometry,
                gather.geometryType, gather.geometrySkinned, gather.missingShape, gather.missingBuffer,
                gather.descriptorMismatch, gather.invalidTransform, gather.nullProperty, gather.callbackFailures,
                gather.cachedCalls, gather.cachedPasses, gather.invalidCachedLists, gather.immediateCalls,
                gather.shaderType, gather.materialType, gather.deformation,
                g_inheritedObservations.load(), g_scopedVisitors.load(), g_framesSkipped.load(), g_qualityGuard ? 1 : 0,
                g_upgradeLimitWrites.load(), dtl::budget::MeasuredKeepFree(), TotalNearVisits(), g_upgradeHolds.load(),
                g_upgradeHold.load() ? 1 : 0);
            // What the last finished native round offered: the share of the
            // engine's texture memory this plugin can lower at all.
            const auto bank = (g_round.load(std::memory_order_relaxed) - 1) & 1;
            const auto count = [bank](Coverage c) { return g_coverageTextures[bank][c].load(std::memory_order_relaxed); };
            const auto mb = [bank](Coverage c) { return g_coverageBytes[bank][c].load(std::memory_order_relaxed) >> 20; };
            logger::info("[lod-cov] backend=FO4 offeredTextures={} offeredMB={} nativeFixedTextures={} nativeFixedMB={} "
                         "unmeasuredTextures={} unmeasuredMB={} noRendererVisits={} trackedResidentMB={} nativeTextureMB={}",
                count(kOffered), mb(kOffered), count(kNativeFixed), mb(kNativeFixed), count(kUnmeasured), mb(kUnmeasured),
                count(kNoRenderer), resident >> 20, (g_nativeTextureBytes ? *g_nativeTextureBytes : 0) >> 20);
            if (const auto host = Vram::ReadHostMemory(); host.valid)
                logger::info("[lod-mem] backend=FO4 privateMB={} workingSetMB={} availableMB={} trackedResidentMB={}",
                    host.privateBytes >> 20, host.workingSet >> 20, host.available >> 20, resident >> 20);
            static std::atomic<std::uint32_t> holdReport{ 0 };
            if ((holdReport.fetch_add(1, std::memory_order_relaxed) + 1) % 5 == 0) LogHolds();
            LogLoadCap();
            return;
        }
        logger::info("Texture LOD: {} objects measured, {} texture answers, {} textures tracked, {} below full size "
                     "(~{} MB), native upgrade limit written {} times, {} visits within NoLowerRadius, raises held {} times",
            g_objectsMeasured.load(std::memory_order_relaxed), g_texturesAnswered.load(std::memory_order_relaxed),
            tracked, lowered, missing >> 20, g_upgradeLimitWrites.load(std::memory_order_relaxed),
            TotalNearVisits(), g_upgradeHolds.load(std::memory_order_relaxed));
        if (const auto failures = TextureLifecycle::CallbackFailures())
            logger::warn("Texture lifecycle callback failures: {}", failures);
        LogLoadCap();
    }

    bool SetActive(bool a_active)
    {
        if (!g_installed.load(std::memory_order_acquire) || g_failedSafe.load(std::memory_order_acquire))
            return Active();
        const std::uint32_t next = a_active ? g_configuredPassthrough : 2;
        auto current = g_passthrough.load(std::memory_order_acquire);
        for (;;) {
            if (current == kFailedSafePassthrough || g_failedSafe.load(std::memory_order_acquire)) return false;
            if (current == next) return Active();
            if (g_passthrough.compare_exchange_weak(current, next, std::memory_order_acq_rel, std::memory_order_acquire))
                break;
        }
        if (!a_active) g_releaseLimit.store(true, std::memory_order_release);
        const auto smaller = a_active ? 0 : TextureShrink::Read().shrunk;
        logger::info("Texture LOD switched {}{}", a_active ? "on" : "off",
            smaller ? " (textures created smaller under the size limit keep that size until they load again)" : "");
        return Active();
    }

    bool Active()
    {
        return g_installed.load(std::memory_order_acquire) && !g_failedSafe.load(std::memory_order_acquire) &&
            Passthrough() != 2;
    }

    const char* PlanStep()
    {
        return g_planStep.load(std::memory_order_relaxed);
    }

    void SetTextureLimit(std::uint32_t a_edge)
    {
        const std::uint32_t edge = a_edge == 512 || a_edge == 1024 || a_edge == 2048 ? a_edge : 0;
        std::uint32_t before = 0;
        auto packed = g_limitState.load(std::memory_order_acquire);
        for (;;) {
            before = static_cast<std::uint32_t>(packed & 0xFFFFFFFFu);
            if (before == edge) return;
            const std::uint32_t nextGen = static_cast<std::uint32_t>(packed >> 32) + 1u;
            const std::uint64_t next = (static_cast<std::uint64_t>(nextGen) << 32) | edge;
            if (g_limitState.compare_exchange_weak(packed, next, std::memory_order_acq_rel, std::memory_order_acquire))
                break;
        }
        if (!g_installed.load(std::memory_order_acquire)) {
            if (edge) logger::warn("Texture size limit of {} pixels not applied: texture LOD is not installed (the mod is "
                                   "disabled, or ScreenSize and Budget are both off)", edge);
            return;
        }
        // Textures created smaller stay that size: a larger limit, or none, reaches them when they load again.
        const bool larger = before && (!edge || edge > before) && g_loadCapOn.load(std::memory_order_relaxed);
        const char* later = larger ? "; textures already loaded keep their size until they load again" : "";
        if (edge) logger::info("Texture size limit on: every texture at most {} pixels{}", edge, later);
        else logger::info("Texture size limit off{}", later);
    }

    void SetNoLowerRadius(std::uint32_t a_units)
    {
        const auto units = g_configuredPassthrough ? 0u : a_units;
        if (g_noLowerRadius.exchange(units, std::memory_order_relaxed) == units) return;
        if (!g_installed.load(std::memory_order_acquire)) return;  // nothing lowers textures
        logger::info("No lowering within {} units of the camera", units);
    }

    void SetExceptions(bool a_on)
    {
        const bool on = a_on && !g_configuredPassthrough && !g_exceptionPatterns.empty();
        if (g_exceptions.exchange(on, std::memory_order_relaxed) == on) return;
        g_planVersion.fetch_add(1, std::memory_order_release);
        if (!g_installed.load(std::memory_order_acquire)) return;
        if (on) logger::info("Full detail for hair, grass and thin objects ({} path patterns)", g_exceptionPatterns.size());
        else logger::info("Exceptions off: hair, grass and thin objects are managed like other textures");
    }

    void SetDisableInInteriors(bool a_on)
    {
        const bool on = a_on && !g_configuredPassthrough;
        if (g_disableInInteriors.exchange(on, std::memory_order_acq_rel) == on) return;
        if (!on && g_inInterior.exchange(false, std::memory_order_acq_rel)) {
            g_planVersion.fetch_add(1, std::memory_order_release);
        }
        if (!g_installed.load(std::memory_order_acquire)) return;
        logger::info("Disable in interiors {}", on ? "on" : "off");
    }
}
