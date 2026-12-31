#pragma once
// GPU rain system: simulation (compute), water maps, and the windshield composite.

#include <d3d11.h>

#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "config/config.h"
#include "core/runtime_stats.h"
#include "game/game_state.h"
#include "hooks/d3d11_hooks.h"
#include "simulation/projection_finder.h"
#include "telemetry/game_memory.h"

namespace rr {

// What is known about the game's current frame. The plugin fills it from its D3D11 hooks; tools/rain_lab synthesises it.
struct FrameInputs {
    ID3D11Texture2D* backBuffer = nullptr;          // image the water is composited onto
    ID3D11Resource* sceneDepth = nullptr;           // scene depth buffer, when identified
    std::optional<sim::ProjectionInfo> projection;  // known camera projection; empty = discovered from game constants
    int depthReversed = -1;                         // the scene depth's convention (1 reversed, 0 standard, -1 unknown)
};

// Deterministic scenario control used by the automated tests (test harness) and the debug panel.
// A vehicle coming the other way for a test (src/simulation/traffic_tracker.h AddSynthetic): its kind (sim::VehicleKind: 0 car,
// 1 van, 2 bus, 3 truck), speed, how far ahead of the windshield it is now and how far across (m, negative: on the left).
struct TestVehicle {
    int kind = 3;
    double speedKmh = 80.0;
    double ahead = 120.0;
    double lateral = -3.7;
};

// A vehicle AHEAD for a test (2026-11-17; src/simulation/follow_spray.h; harness 'override lead', rain_lab's follow_* scenarios): its kind
// (sim::LeadKind: 0 car, 1 van, 2 bus, 3 semi), its gap (seconds at the faster of my speed and its own - at least 1 m/s -, or metres), its
// speed (km/h; negative: mine) and how far across
// (m, + to my right). Its spray reaches the glass with [Visual] VehicleSpray above 0 and the new look; no real vehicle is detected yet.
struct TestLead {
    int kind = 3;
    double gap = 1.0;
    bool gapSeconds = true;
    double speedKmh = -1.0;
    double lateral = 0.0;
};

// Water laid into the windshield's sheet for a test (rain_lab's sheet_* scenarios, the harness): a rectangle or an ellipse
// {u0, v0} .. {u1, v1} in metres of glass space (u across from the centre, v up from the bottom edge), depthMm deep. `once`:
// laid in one frame and then dropped from the overrides; otherwise depthMm is a rate (mm/s) for as long as it stays set.
// It goes through the sheet kernel's deposit path, so the ledger counts it as deposited.
struct SheetInject {
    double u0 = -5.0, v0 = 0.0, u1 = 5.0, v1 = 5.0;
    double depthMm = 0.3;
    bool ellipse = false;
    bool once = true;
};

struct SimOverrides {
    std::optional<double> speedKmh;        // straight-line driving speed replacing telemetry motion
    std::optional<double> lateralAccel;    // m/s^2 (curve), positive = turning right
    std::optional<double> longitudinalAccel; // m/s^2, positive = accelerating
    std::optional<double> windSpeed;       // m/s
    std::optional<double> windFromDeg;
    bool windRelative = false;             // windFromDeg relative to the truck: 0 from ahead, 90 from the right, 180 from behind
    std::optional<double> rainIntensity;   // 0..1
    std::optional<double> cover;           // 0..1
    std::optional<int> wiperMode;          // 0 off, 1 intermittent, 2 slow, 3 fast
    std::optional<TestLead> lead;          // a vehicle ahead whose spray reaches the glass (it stays until 'override lead off' or clear)
    std::optional<bool> interior;          // force the interior-camera visibility
    std::optional<bool> gameBlades;        // false: the game's own blades are not read (the tracker follows them in the picture)
    std::optional<bool> parkedClear;       // false: a parked blade leaves the water under it (A/B of the park clearing)
    std::optional<bool> worldGlass;        // true: the world's glass draws are replayed like the cabin's (a look at what the cabin's filter leaves out)
    std::optional<bool> fogRest;           // false: the condensation beside the panes by its rules before 2026-11-10 (A/B: a gauge cover fogged)
    std::optional<bool> cameraFix;         // false: the water is mapped through the modelled camera only (A/B of the game's camera)
    std::optional<bool> cabinCam;          // false: the game's camera is not taken from its cabin draws (A/B: the windshield pane's way)
    std::optional<bool> cabinHold;         // false: a cabin frame with no interior mesh known takes the modelled camera, as before 2026-11-17
    std::optional<bool> cabinFov;          // false: the composite's field of view is the processor's even with the cabin draw's camera (before 2026-11-17)
    std::optional<bool> gameDropDraws;     // false: the game's raindrop draws are not read, as when the game has no rain of its own
    std::optional<bool> enginePanes;       // false: the game's panes are not taken from the engine's objects (A/B: placed from views)
    std::optional<int> cabinRule;          // 1, 2 or 4: only that rule of ReadCabinConstants may tell the interior model's meshes (tests)
    std::optional<bool> paneBox;           // false: the panes' passes keep the processor's scissor with the game's own camera too (A/B)
    std::optional<bool> engineBlades;      // false: the wipers go by the raindrop draws' lanes, the tracker or the model, as before the
                                           // engine's own blades were read (A/B)
    std::optional<bool> fogWipers;         // false: the condensation leaves the wipers out, as the water's glass does (A/B)
    std::optional<bool> bladeOffset;       // false: an arm's blade keeps its fitted offset beside the arm's line (A/B of the blade's own
                                           // offset of each frame, from the engine's blades)
    std::optional<bool> engineTravel;      // false: a door window's travel is the one read in the picture, not the engine pane's (A/B)
    std::optional<bool> engineSeed;        // false: a door window waits for a view of its glass, as before it was laid on the engine's
                                           // pane first (A/B)
    std::optional<bool> sealWater;         // false: the water of a door window's glass that goes into the door stays on it, as before
                                           // the seal wiped it (A/B, shaders/seal.hlsl)
    std::optional<bool> viewSeams;         // false: a view's wide blurs stop at its own edge in a picture of several views, as before
    std::optional<bool> lightSeams;        // false: each view's lamps' map its own picture's alone (sparks and halos end at the seam), as before 2026-11-17
    std::optional<double> waterScale;      // the reference water's picture against the output (0.4..1; 1: the output's size, as before 2026-11-17; unset: by the preset)
    std::optional<bool> learntBend;        // false: the windshield's glass without the map of its bend learnt from the views (A/B with the
                                           // way below)
    std::optional<bool> unclaimedGlass;    // false: glass no pane holds, with the engine's memory read, is left dry as before
    std::optional<bool> calibGameCam;      // false: a calibration view through the modelled camera only, gated by its gap to the game's (before 2026-11-16)
    // true: the GPU's time of each part of the windshield's simulation and of the composite (RuntimeStats::gpuSimPassMs, gpuPassMs) - set by
    // the test harness while it runs and by rain_lab, their only readers; off in play, where those timestamps and their read-backs cost
    // the frame for nothing (2026-11-17, performance). The plugin's total GPU time (the panel, the log, the dynamic quality) is always timed.
    std::optional<bool> partTimings;
                                           // (RainSystem::Impl::TakeUnclaimedGlass, 2026-11-16)
    std::optional<bool> paneLink;          // true: the windshield's glass past its plane's reach taken where it runs on to the pane's own
                                           // glass (A/B: composite.hlsl WindshieldLinked, 2026-11-15; with learntBend false)
    std::optional<bool> flatWater;         // the windshield's water at the point where the view ray meets its pane's plane - as the game's
                                           // own drops and another rain mod's water lie on a pane with no depth map - (true) or at its
                                           // glass's own point (false). Unset: the flat, in both games (composite.hlsl FlatWater,
                                           // 2026-11-15)
    std::optional<bool> drawPane;          // false: without the engine's objects (another version of the game; `enginepanes 0`) the
                                           // windshield is measured on its glass view by view, as before it was laid on the pane the
                                           // game's raindrop draws place (A/B: RainSystem::Impl::windshieldByDraws)
    std::optional<bool> glassMargins;      // false: with the water on the flat, the windshield's simulated rectangle stays the engine's
                                           // pane - no margins grown to where its glass was seen to go on (A/B: sim::GlassMargins)
    std::optional<bool> mirrorCabPane;     // false: no second side window laid as the other wall's engine pane mirrored (A/B: the Ford
                                           // Crown Victoria's left rear door glass, which the game gives no pane)
    std::optional<int> bladeLag;           // the engine's blade reading the sweep is fed with, forced: 1 the reading before the picture's
                                           // own Present (the game's own lane timing), 0 the picture's own (the sweep led a frame's turn
                                           // on). Unset: the one the pictures show, found by itself - RainSystem::Impl::PictureLag
    std::optional<bool> bladePicture;      // false: the sweep on the game's own lane whatever blade the picture shows, as on the morning of
                                           // 2026-11-15 (A/B)
    std::optional<bool> laneLead;          // false: the water the blades push is not put on the game's lane (its drops_moving_offset ahead of
                                           // the blade) but at the old margins (A/B)
    std::optional<bool> engineDoors;       // false: the door windows are measured, followed and cut from the picture, as before they went
                                           // by the engine's pane, its mask texture and its travel (A/B)
    std::optional<bool> engineWindshield;  // false: the windshield's pane is the one measured on its glass, as before it was the
                                           // engine's own pane, kept for good (A/B)
    std::optional<bool> sideCabinCam;      // false: a side view's water is placed by the main view's camera turned, as before its own
                                           // cabin draws were read (A/B)
    std::optional<bool> windowRimCut;      // false: a lowered door window is cut by its top edge's shape and at its sides on every
                                           // vehicle, as before the rim was told (A/B)
    std::optional<bool> bladeShift;        // false: the wiper wall follows the game's blade as read (A/B of the drawn blade's offset)
    std::optional<double> filmRelief;      // how strongly the rain's film is drawn as water (0 not at all .. 1 as built; shaders/common/
                                           // film_relief.hlsli, WATER_PHASE stage A1). Unset: RainSystem::Impl::kFilmRelief
    // Tests only (harness 'override filmtune a b ...', rain_lab --film-tune a,b,...; as built: 1 1 1 1 1 64 1 1 1 1): the ripples'
    // slope, their crests' spacing, the craters' depth, how much the relief squeezes the view and the film's depth as the relief
    // takes it (each times this), the most a pixel is squeezed (pixels of scene), the rain's impacts, the ripple trains' turns off
    // the flow, how long their crests are across it and the speed of their groups (each times this).
    double filmTune[10] = {1.0, 1.0, 1.0, 1.0, 1.0, 64.0, 1.0, 1.0, 1.0, 1.0};
    // The water's look: 0 the one until 2026-11-15, 1 the rebuild after the reference look (one surface, one material; shaders/composite.hlsl
    // LookWater). Unset: RainSystem::Impl::kLook. lookTune: that material's numbers in the order of composite.hlsl's LookNumbers
    // (harness 'override look N' and 'override looktune a b ...', rain_lab --look N and --look-tune a,b,...); a negative entry keeps
    // the built-in value.
    std::optional<int> look;
    static constexpr int kLookTuneCount = 32;
    double lookTune[kLookTuneCount] = {-1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0,
                                       -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0};
    std::optional<bool> oneWater;          // true: the sheet a hard impact leaves is water like the rest (it takes in the drops it
                                           // lands on, a drop running through it takes it, it draws together into a bead); false: a
                                           // picture, its water spread over the pane's film (the way until 2026-11-15). Unset:
                                           // RainSystem::Impl::kOneWater (WATER_PHASE stage I)
    std::optional<bool> pillarGutter;      // the water that leaves the windshield over a side edge: true, it runs down the pillar's
                                           // channel and only the surplus crosses to the door glass, at road speed, late and low
                                           // (src/simulation/pillar_gutter.h); false, all of it is laid on the door glass at once, at
                                           // the height it left at (the way until 2026-11-15). Unset: RainSystem::Impl::kPillarGutter
    std::optional<bool> waterFault;        // true: every frame counts as without its scene depth - no water can be drawn (a test of
                                           // what the player sees then: the notice, the game's own drops shown again)
    std::optional<double> cameraHeadingDeg; // the modelled camera turned this much (deg, + left) off the head read: a head-tracking
                                            // device's view, which the game turns past that head (tests of the pane's placement)
    std::optional<bool> paneTurnGuard;     // false: views that turn the game's windshield pane place it as before 2026-11-12 (A/B)
    std::optional<bool> lod;
    // A door window's water and condensation drawn by its glass's top read on the GPU this frame (harness 'override windownow 1') or by
    // the follower alone (the default). Off by default since session sw04 (2026-11-12): one frame's reading of the bands - 4.7 cm each
    // on the MAN Lion's Coach's door window - swings by centimetres from frame to frame, and the water and the veil jumped with it
    // (the user: "a chuva e condensação se moveu tudo errado teleportando bugado"); the follower filters that out.
    std::optional<bool> windowNow;
    // A bus's door window: its sliding glass by the game's own mask (true, the default; harness 'override doormask 0'), and the mask's
    // orientation turned for a test (bit 0: u, bit 1: v; 'override doormaskflip n').
    std::optional<bool> doorMask;
    // The game's steering camera rotation turned into the camera (true, the default; harness 'override steercam 0').
    std::optional<bool> steerCam;
    // A bus's passenger windows simulated or not, over [Visual] BusPassengerWindows (tests: harness 'override buswindows 0|1').
    std::optional<bool> busWindows;
    // Parts of the composite left out, to time each (bits: 1 drops' taps, 2 micro droplets, 4 sheet and film optics, 8 blade streaks,
    // 16 condensation, 32 night glare, 64 cone average; harness 'override perfmask N', rain_lab --perf-mask N). Tests only.
    int perfMask = 0;
    // The composite's lighter variants (true, the default; harness 'override variants 0': the one with every part, for A/B).
    std::optional<bool> compositeVariants;
    std::optional<int> doorMaskFlip;
    // ...and whether the glass in the window's rectangle outside the sliding glass's own pane is fixed glass too ('override
    // doormaskoutside 0/1'; the default: Impl::kDoorMaskOutside).
    std::optional<bool> doorMaskOutside;
               // false: every pane stepped every frame, as before 2026-11-12 (the level of detail off, A/B)
    std::optional<bool> wiperStreaks;      // false: the blades leave no lines of water (A/B of the wipe record's streaks)
    std::optional<double> cabinWear;       // 0..1 replacing the cabin's wear the game reports (the blades' damage, the rain tests)
    std::optional<double> residue;         // 0..1 replacing the blades' residue in use (Wipers.ResidueSource/Residue)
    // The reference water's worn blades (shaders/common/fxw_wear.hlsli), A/B only: which of their modes run (bits: 1 smear film, 2
    // rivulets, 4 chatter, 8 tip, lift and claws, 16 torn piece; unset: all - harness 'override wearmodes N', rain_lab --wear-modes N),
    // and the softening of the view behind a smear (0..1; unset: 0 - the user retired the film's veil on 2026-11-09; harness
    // 'override wearveil x', rain_lab --wear-veil x).
    std::optional<int> wearModes;
    std::optional<double> wearVeil;
    // The light a smear's bands scatter (0..1 of the light through a fully seen smear; unset: hlsl::kFxSmearHaze - harness 'override
    // wearhaze x', rain_lab --wear-haze x; 2026-11-17).
    std::optional<double> wearHaze;
    std::optional<bool> airConditioning;   // the cabin's air conditioning switch (the interior fog's tests)
    std::optional<double> cabinDampness;   // 0..1: while given, the cabin's air is this damp and the glass fogged as that air leaves
                                           // it after a long while (the interior fog's tests: no minutes of waiting)
    std::optional<TestVehicle> testVehicle; // taken at the next frame: a vehicle coming the other way (its spray, the rain tests)
    std::optional<SheetInject> sheetInject; // water laid into the windshield's sheet (the sheet tests)
    // The water sheet's ridge depth (mm) over which a head over dry glass sheds as a drop, keeping 2/3 of it; 0: no shedding
    // (A/B of the ridge shedding; unset: the solver's own, kSheetShedDepth).
    std::optional<double> sheetShedMm;
    // The water in the wheel tracks (mm) the passing vehicles throw, replacing the road's own (sim::RoadWater): the spray tests
    // run on a road as wet as their rain makes it after a while, or deeper.
    std::optional<double> roadDepthMm;
    // true: what the blades' load makes no drop of waits in its bins instead of riding on ahead of the blade in the sheet (A/B of the
    // bow wave's ride, shaders/sheet.hlsl CSSheetWipeEmit).
    bool sheetWipeHold = false;
    // false: while the sheet runs, the blades' load does not take back what their carried drops spill (A/B of the spill's return).
    bool sheetWipeSpill = true;
    // true: the left and right door windows exist with a synthetic geometry (a 1.0 x 0.78 m pane 1 m either side of the cabin's centre,
    // its bottom 10 cm under the windshield's) when the cab has measured none, with the glass lowered by testWindowDrop (m): the lab's
    // way to run the water that leaves the windshield's edge onto them (src/simulation/edge_runoff.h). Never set by the game.
    bool testWindows = false;
    double testWindowDrop = 0.0;
    // With testWindows: the door windows' glass moves instead of standing at testWindowDrop - runs of {from (s on the window clock), speed
    // (m/s, + down), the travel it stops at (m below the closed top)}, in time order, each until the next one starts. The plugin reads
    // that glass as the composite would (5 mm sample rows, two frames late), follows it (sim::WindowMotion) and moves the water with it,
    // logging each frame of the move: the lab's way to run a moving window's water through the plugin's own path. Never set by the game.
    struct WindowRun {
        double from = 0.0, speed = 0.0, travel = 0.0;
    };
    std::vector<WindowRun> testWindowPath;
    // The windshield drawn as the game's own glass, for a test (rain_lab --glass-wrap): its plane, its ends curving back toward the eye by
    // `bend` (m) at its side edges over the outer `band` (m) of its half-width (a parabola in the glass's x: a cab's wrap at the A-pillars,
    // about 0.11 m on the Volvo FH16 2012), and its glass `step` (m) nearer the eye from glass x = stepAt toward the nearer end (x > stepAt
    // when stepAt > 0, x < stepAt when negative): a seam where one layer of glass ends. bend and step >= 0 (toward the eye). Filled into
    // the game glass buffer every frame (the first glass hit along each pixel's ray, no depth test against the scene), so that the
    // composite runs its game-glass path - the water on the glass's own point and that mapping's derivatives - on a glass of known shape.
    // The windshield only (not with testWindows); never set by the game.
    struct TestGlass {
        double bend = 0.0, band = 0.3;
        double step = 0.0, stepAt = 0.0;
    };
    std::optional<TestGlass> testGlass;
    // true: the sheet's ledger is read back exactly two frames after its copy, waiting for the GPU when it is behind, instead of
    // whenever the copy happens to be ready. The step rule then sees the same rates on every run and build, so the water of two builds
    // can be compared cell by cell (rain_lab --sync-ledger). The plugin never waits. Never set by the game.
    bool sheetLedgerSync = false;
};

class RainSystem {
public:
    RainSystem();
    ~RainSystem();
    RainSystem(const RainSystem&) = delete;
    RainSystem& operator=(const RainSystem&) = delete;

    bool Init(ID3D11Device* device, ID3D11DeviceContext* context, const Config& config);
    bool Ok() const; // false once the simulation could not be (re)created or the device was removed
    void ApplyConfig(const Config& config);
    void ReleaseScreenResources();

    // Render thread, once per presented frame: advances the simulation. When nothing was composited before the HUD
    // during this frame (and the configuration allows it), composites onto the back buffer as a fallback.
    void OnPresent(double dt, const game::TelemetrySnapshot& telemetry, GameMemory& memory, const FrameInputs& frame, const Config& config,
                   RuntimeStats& stats);

    // Mid-frame (render thread, from the frame tracker): copy of the scene depth while it is still valid.
    void CaptureDepth(ID3D11Resource* depth);
    // Mid-frame: composites the water into the finished scene image right before the game's final pass (upscale + HUD).
    bool CompositeBeforeHud(ID3D11Resource* scene, const game::TelemetrySnapshot& telemetry, const Config& config, RuntimeStats& stats);

    // CPU time of this frame's work by part (ms), from the before-HUD composite to the end of OnPresent, for the hitch report
    // (src/core/plugin.cpp): the parts that took over 0.05 ms as text; in *beforeHudMs the part spent inside the game's frame
    // (the before-HUD composite), outside the Present work. Starts the next frame's count.
    std::string TakeCpuSections(double* beforeHudMs);

    // Constant-buffer data written by the game (projection discovery), called from the context hooks.
    void OnGameConstantData(const void* data, std::size_t size);
    bool WantsConstantScan() const;
    // Diagnostics, for the log: how much of the game's mapped constants each part of that reading copied since the last
    // report (KB a frame), and how the main view's matrix and the frame's first view were found. Resets the counts.
    std::string ConstantsReport();
    // Diagnostics for the log (every minute; SessionWaterReport keeps the session's totals): in how many frames since the last
    // call the water was drawn, before the HUD or at Present, and why not in the others - the camera outside the cabin, settling
    // after a camera or truck change, no truck, the simulation off, paused, fading in, dry glass at rest, no scene depth that
    // frame, the camera's projection unknown, nothing to draw.
    std::string TakeWaterReport();
    std::string SessionWaterReport() const;
    // The last frame's water for the flight recorder (src/core/flight_recorder.h): 1 drawn before the HUD, 2 drawn at Present, the
    // reasons for none from 3 on in TakeWaterReport's order; WaterOutcomeName gives the words, WaterOutcomeIsFault the reasons that
    // are no choice or state of the player's (no scene depth, the projection unknown, no picture, nothing to draw).
    int LastWaterOutcome() const;
    static const char* WaterOutcomeName(int outcome);
    static bool WaterOutcomeIsFault(int outcome);
    // Which fault an outcome is (0 none; 1 no scene depth that frame, 2 the camera's projection unknown, 3 no picture to draw on,
    // 4 nothing to draw, 5 before the HUD only and no HUD drawn): what the player is told when the water stays away
    // (Plugin::UpdateWaterFault, 2026-11-15 - until then nothing on the screen said so).
    static int WaterFaultKind(int outcome);
    // For the developer's tests only: every view's far plane counts as the same, as on a game without a graphics mod that
    // extends the main view's (there the frame's first view cannot be told from the main one by its far plane).
    static void SetTestSameFarPlane(bool on);
    // For the developer's tests only: the game's constants are read as before 2026-11-11 (the first megabyte of the first
    // upload searched for a first view in every frame, scans every 4th frame to the uploads' ends, the main view's matrix
    // searched from its upload's start) - the reading to compare the present one with, in the same build.
    static void SetTestOldConstantsRead(bool on);

    SimOverrides& Overrides();
    // Test harness: counters cumulative since this call (wiper tracking, blade cover, drops a blade passed, window events,
    // configuration changes); a separate store for the wiper arms measured during tests; a truck change as if the game
    // had sent a new truck configuration.
    void ResetTestCounters();
    void RequestConstantsDump(); // the next scanned frame's constant uploads (up to 8) saved as files (diagnostics)
    void ForgetCabinMeshes();    // test harness `cabin_reset`: the interior model's meshes are told again (ReadCabinConstants)
    // Test harness `dump_glass`: the next frame's cabin draws (vertex-shader constants; the glass draws' geometry buffers too) and
    // the engine's own glass panes, written raw into `folder` for offline study (graphics/glass_mesh_probe.h).
    void RequestGlassProbe(const std::filesystem::path& folder, const std::string& name, bool everyDraw);
    // Test harness: the scene depth and the game glass at these screen pixels, read back and logged at
    // the next composite (diagnostics: whole-texture copies and a waiting map).
    void ProbeDepth(std::vector<std::pair<int, int>> pixels);
    // Test harness: the vertical field of view each of the next `frames` composites uses, with the scan state, in the log.
    void TraceFov(int frames);
    // Test harness: the game's scene depth of the next frame written raw to <base>_<tag>.bin after these draws of its first
    // single-target main-view pass and at the depth-ready event (diagnostics).
    void DumpDepth(const std::filesystem::path& base, std::vector<int> draws);
    void UseTestWiperStore(bool test);
    // The test window's drive without the engine's memory (dev_extension.cpp, kRROverrideEngineMemory): while it lasts, what is
    // measured goes to stores of its own (*.nomemory.txt), and the stores in use before come back when it ends - the player's own
    // keep what the plugin measured with the memory read. Taken where the vehicle starts over (call ForceTruckReset after it).
    void BorrowTestStores(bool on);
    bool NoMemoryDrive() const; // (that drive is on, or asked for)
    void ForceTruckReset();
    // Folder where per-truck data is kept (the wiper arms measured on each truck); unset: nothing is kept.
    void SetStoreDirectory(const std::filesystem::path& dir);
    void ResetSimulation();
    // The game's picture drawn as several views side by side (its multi-monitor modes; FrameTracker::ViewLayout): every view's
    // rectangle in the picture and the size it is rendered at, in the order the game renders them, and the main one - the camera
    // projection looked for is of its size, its water is drawn into its rectangle, and each side view's into its own with the
    // camera turned as the game turns that view. count < 2 or main < 0: a single view over the whole picture.
    static constexpr int kMaxViews = 8;
    struct ViewPlacement {
        int left = 0, top = 0, right = 0, bottom = 0;
        unsigned width = 0, height = 0;
        bool placed = false; // it reached the picture last frame
    };
    void SetViewLayout(int count, int main, const ViewPlacement* views);
    // A side view's depth complete (FrameTracker::onViewDepthReady) and its raindrop draws (onViewGlassDrops: the turn of its
    // camera from the main one is measured from them).
    void CaptureViewDepth(int view, ID3D11Resource* depth);
    void OnViewGlassDrops(int view, UINT draw, ID3D11Buffer* vsConstants, UINT first, UINT num);
    // A side view's water was drawn last frame: its raindrops of the game are left out too (FrameTracker::HideSideViewDrops).
    bool SideViewsDrawn() const;
    // VR (the game started with -experimental_vr and a headset runtime; the design notes): the views are the eyes. The
    // water goes into each eye's texture before its interface (CompositeEye, from FrameTracker::onBeforeEyeUi), never into the
    // window's mirror (no water before the window's HUD nor at Present). The eyes' cameras: the main one as any main view, not
    // turned to the middle of the picture; the other moved apart from it as the game's raindrops in both tell.
    void SetVr(bool on);
    // The game's steering camera rotation option of the profile in use (game/steer_setting.h): `known` false when it could not be
    // read - the turn is then the learnt one alone.
    void SetSteerSetting(bool known, bool on, double value, bool reverse);
    bool CompositeEye(int view, ID3D11Resource* eyeTexture, const game::TelemetrySnapshot& telemetry, const Config& config, RuntimeStats& stats);
    // Test harness ("override clear"): the vehicles coming the other way (tracker, passes, read-backs in flight), what they
    // throw at the cab and the water sheet of every pane are cleared; the sheet's ledger starts from zero.
    void ClearOncoming();
    // The windshield sheet's depth (mm, glass space rows from the top of the texture) read back now: size, texel size (m) and
    // the values, for rain_lab's --dump-sheet. Waits for the GPU. False when there is no sheet.
    bool ReadSheet(int pane, unsigned& width, unsigned& height, double& texelX, double& texelY, std::vector<float>& depthMm);
    // The pane's water surface as the resolve drew it (its mip 0, four floats a texel: height mm, coverage, radius x coverage, core x
    // coverage), the sheet's whole state (four floats a cell: depth mm, velocity m/s along glass x and y, turbidity; empty when the pane
    // has no sheet) and its waves' clock (shaders/sheet.hlsl CSSheetWaves: how far the roll waves and the ripples have run, mm, and their
    // speeds, m/s), read back now for rain_lab's --dump-surface. dropField: the drops' summed field plus their impact sheets' height
    // under each texel of the surface (shaders/splat.hlsl PSHeight; 0 where no drop reaches). Waits for the GPU. False when there is no
    // surface.
    bool ReadSurface(int pane, unsigned& width, unsigned& height, std::vector<float>& surface, std::vector<float>& dropField, unsigned& sheetWidth,
                     unsigned& sheetHeight, std::vector<float>& sheetState, float waves[4]);
    bool DumpDrops(const std::filesystem::path& csv);
    // The windshield's wipe record (rain_lab): per arm its last stroke - how wet the rubber was and which of its defects left a
    // line (shaders/common/streaks.hlsli) - for counting lines per pass and how they repeat.
    bool DumpWipe(const std::filesystem::path& txt);
    // The windshield's reference-water traces of worn blades (rain_lab --dump-traces; graphics/fx_water.h Traces): four floats a texel
    // (the film um, its droplets, the rivulets, when they were laid) as raw little-endian float32 rows, and a .json beside with the size.
    // Waits for the GPU. False when the windshield has no traces map.
    bool DumpFxTraces(const std::filesystem::path& raw);
    // The windshield's reference-water micro map (round 11; rain_lab --dump-micro): five float32 a texel - the coverage, the droplets'
    // mean radius (mm), their generation, and of the water map's surface under it the trail's mean and the drops' bodies' most over its
    // 2 x 2 texels - as raw rows, row 0 the top of the glass; a .json beside with the size. Waits for the GPU. False: no micro map.
    bool DumpFxMicro(const std::filesystem::path& raw);
    // The windshield's reference-water drops (round 11; rain_lab --dump-fx): one line a live drop - place (atlas units), velocity, life,
    // size, seed, stick, wiper state, impact. Waits for the GPU.
    bool DumpFxDrops(const std::filesystem::path& csv);
    // Debug (glass identification): repaints draws [first, first + count) of pass `pass` in solid colours (palette
    // magenta, cyan, yellow, red, green, blue, orange, white) until `pass` < 0.
    void SetDrawHighlight(int pass, int first, int count);
    // The side windows' glass-position readings in the log, once a second per window (harness: debug_window on|off).
    void SetWindowDiagnostics(bool on);
    // Every reading of the door windows' glass and every frame of their trackers into a CSV (harness: window_trace <name>|off);
    // an empty path closes it. False: the file could not be written.
    bool TraceWindows(const std::filesystem::path& csv);
    // Every game draw (render thread, from the frame tracker); glass draws of the transparent scene pass are replayed
    // into the game glass buffer.
    // transparentScenePass: a single-target pass on the scene depth after this frame's main-view G-buffer; sideView >= 0: after
    // that side view's G-buffer instead (its glass goes into its own buffer).
    void OnGameDraw(const hooks::DrawArgs& args, UINT passIndex, UINT drawIndex, bool transparentScenePass, int sideView = -1);
    // Whether OnGameDraw wants the draws outside a view's single-target pass too: only a debug tool (the mesh probe, the highlight).
    bool WantsEveryDraw() const;
    // The game's raindrop draws in the cabin (draw 0 and 1 of that pass, from the frame tracker), with the vertex
    // shader's constants bound for them: their window frames and wiper blades, copied for this frame's wiping.
    void OnGameGlassDrops(UINT draw, ID3D11Buffer* vsConstants, UINT first, UINT num);
    // Render thread, right before one of the game's raindrop draws the frame tracker would leave out (GameDrops::Hide): true keeps it -
    // a bus's passenger window while its water is not simulated ([Visual] BusPassengerWindows off), told by the pane's own drop
    // textures the draw carries (simulation/salon_drops.h). False at once on a truck and while the salon is simulated.
    bool KeepGameDropDraw();

    // Last windshield-calibration input (depth grid + camera) as text, for offline analysis (rain_lab --calib).
    bool DumpCalibration(const std::filesystem::path& file);
    // The next `samples` read-backs of the moving contact on the windshield (the game's wiper blades) as CSV, for offline
    // analysis (rain_lab --wiper-samples). The game's wipers must run.
    bool DumpWiperSamples(const std::filesystem::path& csv, int samples);
    // The game's own blade segments kept for the arms' fit (pane metres, per lane) and the map onto the glass, as CSV.
    bool DumpGameBlades(const std::filesystem::path& csv);
    // Test harness `trace_blades <name> <frames>`: for that many frames, the windshield's blades as the engine's pane objects hold
    // them at each Present (rows E) and as each frame's raindrop draw carried them (rows D, by the frame of the draw) - which
    // frame's drawn blade the memory holds at a Present.
    bool TraceBlades(const std::filesystem::path& csv, int frames);
    // The next `rows` read-backs of the wiper state as CSV, one line per arm: the game's angle, how far the blade seen in the
    // depth lies from it, the turn, the sweep the water was wiped over, the wall's shift onto the drawn blade (radians).
    bool DumpWiperAngles(const std::filesystem::path& csv, int rows);
    // Measure the wiper arms again from the game's blades.
    void RemeasureWipers();
    // Robustness item 3, stage 3B: the cabin's projection from the game's raindrop draw while the scan has none (off by default;
    // harness `drop_camera on|off`), and the tests' stand-in for a scan that finds nothing (harness `proj_scan off|on`).
    void SetDropCamera(bool on);
    void ForceProjectionScanOff(bool on);
    // The scan's field of view judged by the game's raindrop draw, a reading off it replaced (on by default; harness
    // `fov_judge on|off` - off is the behaviour before 2026-11-16, for tests).
    void SetFovJudge(bool on);
    void SetFovJudgeTolerance(double share); // (tests: harness `fov_judge_tol <share>`, 0.01 by default)
    bool SaveScreenshot(ID3D11Texture2D* backBuffer, const std::filesystem::path& png);
    // The test harness's burst: `frames` pictures (at most 96), one every `every` frames, kept as copies on the GPU and written
    // as <base>_NNN.png with <base>_times.txt only when the last one is taken - a screenshot's read-back and PNG take tens of
    // milliseconds, and a run of them showed the game at 17 frames a second (session 163b): nothing a blade does at the game's
    // own frame rate could be judged on them. BurstFrame: every frame, with the back buffer; BurstLeft: pictures still to take.
    bool StartBurst(const std::filesystem::path& base, int frames, int every);
    void BurstFrame(ID3D11Texture2D* backBuffer);
    int BurstLeft() const;
    // The test harness's look_at: the heading and pitch (degrees, positive to the left and up) from the eye to the centre of
    // pane slot `pane` (0 the windshield .. 5). A roof window not measured yet: the middle of the cab's roof above the seats;
    // a door window not measured: the other one's mirror image, or beside the seat. `measured`: the pane is known. False for
    // a lower window not known.
    // (fu, fv): the point aimed at on a measured pane, as fractions of its half width and half height from its centre
    // (-1 the left or bottom edge, +1 the right or top edge; ignored for a pane not measured, whose place is a guess).
    bool AimAtPane(int pane, const Vec3& eye, double& headingDeg, double& pitchDeg, bool& measured, double fu = 0.0, double fv = 0.0) const;
    // One pane as the test harness's status lists it ("panes"): whether its glass is measured, where look_at aims for it
    // (aimed false: no aim, a lower window not known), and of a measured pane its size (metres), its centre (cabin space)
    // and its outward normal.
    struct PaneAim {
        bool measured = false;
        bool aimed = false;
        bool active = false; // its water ran in the last frame (a slot known but left out - a measured window on the engine's glass - is not)
        double headingDeg = 0.0, pitchDeg = 0.0;
        double width = 0.0, height = 0.0;
        Vec3 centre{};
        Vec3 normal{};
    };
    PaneAim DescribePane(int pane, const Vec3& eye) const;
    // The cabin's air conditioning - the plugin's own switch, the game has none to read. On, it dries the cabin's air and blows on
    // the glass from the vents: the condensation on the inside of the glass (sim::CabinFog) clears from them upward.
    void SetAirConditioning(bool on);
    // The windshield washer's key (src/simulation/glass_dirt.h).
    void Wash();
    // The washer's reservoir: takes one press's water (false: empty), fills it, the presses left.
    bool UseWasherWater();
    void RefillWasher();
    int WasherWater() const;
    // The panel's "dirty it now" button (to see the effect without driving for it).
    void Soil();
    void CleanGlass(); // BINO QAP: the whole glass washed
    void NewCrack();   // another crack: shape, size and place
    bool AirConditioning() const;
    // How hard the blower runs now, 0..1 of its full speed (it spins up and down over a second or two, and runs at Climate
    // AcIntensity): the level of its sound.
    float BlowerLevel() const;
    // For tests: the cabin's air this damp (0..1) and the glass fogged as that air leaves it after a long while, at once; from
    // there the model runs on (the test harness's "fog").
    void FogUp(double dampness);
    // For tests: the glass taken as never wet, so that dry glass comes to rest after 3 s instead of the minutes the mist's decay
    // asks for after rain (the test harness's "dry_now"; rain or water on the glass still keeps it awake).
    void AssumeDry();
    // The pane slots' count and their names as the log writes them ("windshield", "left window", ...).
    static int PaneCount();
    static const char* PaneName(int pane);
    // The test harness's calibrate_now: the glass measured as soon as the view is steady, not at the next tick (up to 3 s).
    void CalibrateSoon();

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace rr
