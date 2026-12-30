#ifndef RR_SIM_SHARED_HLSLI
#define RR_SIM_SHARED_HLSLI
// Data layouts shared by the C++ host code and the HLSL passes. Every constant buffer is made of float4/uint4 rows so
// C++ and HLSL packing rules can never disagree (static_asserts on the C++ side check the sizes).
#include "common/compat.hlsli"

RR_NAMESPACE_BEGIN

// ---- drop particle (88 bytes)
struct Drop {
    float2 pos;      // glass space metres
    float2 vel;      // m/s
    float2 prevPos;  // position at the start of the frame (trail segment)
    float volume;    // uL; <= 0 means dead
    float age;       // seconds
    uint flags;      // bit0 alive, bit1 sliding, bit2 from wiper/film, bit3 carried by a wiper blade, bits 4..5 the arm
                     // that carried it last, bits 8..31 random seed
    float stretch;   // smoothed speed-dependent elongation (rendering)
    float2 morph;    // ridge shape of water carried by a wiper blade (rendering): along the blade, elongation (aspect - 1)
    float4 lobe;     // coalescence footprint (rendering): xy the absorbed water's lobe from the centroid (m), z its volume
                     // share; the pinned contact line keeps the two-lobed body, which pulls round slowly (w: how fresh
                     // the water a blade laid down is, shaders/sim.hlsl)
    // How it landed (rendering and merging). The shape stays while its contact line stays put: a real drop is left pinned
    // where its impact threw it, not rounded into the same cap as every other (the design notes).
    float2 mark;     // elongation of its footprint: direction x (aspect - 1)
    float theta;     // its own contact angle (rad); 0: the glass's equilibrium angle
    float star;      // the fingers a splash left on its contact line (amplitude, share of its radius)
    float2 sheet;    // kDropSheet: radius (m) and height of the rim (mm) of the sheet of water it stands for. On a sheet star
                     // holds the blade passing over it, (arm + 1) x stroke, and prevPos.x that blade's angle (shaders/sim.hlsl)
};

RR_CONST uint kDropAlive = 1u;
RR_CONST uint kDropSliding = 2u;
RR_CONST uint kDropSecondary = 4u;
RR_CONST uint kDropCarried = 8u;
RR_CONST uint kDropArmShift = 4u; // bits 4..5: the arm whose blade carried the drop last
RR_CONST uint kDropArmMask = 0x30u;
RR_CONST uint kDropBank = 0x40u;     // bit 6: water a wiper blade has carried (kept for the drop's life, shaders/sim.hlsl)
RR_CONST uint kDropSheet = 0x80u;    // bit 7: no drop but the sheet of water a hard impact left: it neither merges nor slides
RR_CONST float kSheetLife = 0.9f;    // s: spread, it holds for about half of this, then breaks up (shaders/splat.hlsl)
// s: how fresh the water a blade has carried is while the blade carries it (Drop.lobe.w); counted down once it is left behind, it is
// laid (a line that runs) after shaders/sim.hlsl's kLaidAfter. A drop born in a blade's bow wave starts with it (shaders/sim_spawn.hlsl).
RR_CONST float kFreshBank = 0.7f;
// uL: carried drops join along the blade only up to a bead of this volume, and one that grows twice as large spreads half of itself
// along the blade (shaders/sim.hlsl): the bow wave stays a fine line along the rubber. The sheet's bow-wave drops are born no larger
// than 2 x this (shaders/sheet.hlsl CSSheetWipeEmit), which a blade carries whole.
RR_CONST float kBankBead = 4.0f;

// ---- spawn request (CPU impacts, GPU nucleation/wiper deposits), 48 bytes
struct SpawnRecord {
    float2 pos;
    float2 vel;
    float volume;
    uint seed;
    float2 mark;  // as in Drop
    float theta;
    float star;
    float2 sheet; // x > 0: a kDropSheet (as in Drop). x < 0: water a blade pushes, born carried by arm -(x + 1) - the sheet's bow wave
                  // (shaders/sheet.hlsl CSSheetWipeEmit): the drop gets kDropCarried, kDropBank and that arm, and no sheet
};
// SpawnRecord.sheet.x of a drop born carried by arm `arm`'s blade, and the arm a record's x names (x < 0).
RR_FN float SpawnCarriedBy(uint arm) { return -((float)arm + 1.0f); }
RR_FN uint SpawnCarrier(float sheetX) { return min((uint)(-sheetX - 0.5f), 3u); }

// A drop's own contact angle, or the glass's `equilibrium` angle when it has none.
RR_FN float DropTheta(Drop d, float equilibrium) { return d.theta > 0.0f ? d.theta : equilibrium; }

// ---- merge accumulator (fixed point, InterlockedAdd)
struct MergeAccum {
    uint volume;  // uL * kVolumeFixed
    int momX;     // (vel.x * vol) * kMomFixed
    int momY;
    int offX;     // ((pos - target pos) * vol) * kOffFixed
    int offY;
};
RR_CONST float kVolumeFixed = 10000.0f;   // 1e-4 uL resolution, up to 429,496 uL
RR_CONST float kMomFixed = 10000.0f;      // (m/s * uL)
RR_CONST float kOffFixed = 100000.0f;     // (m * uL) -> 0.01 mm * uL

// ---- simulation constants (b0 of the compute passes)
struct SimConstants {
    float4 glass;    // x width (m), y height (m), z dt (s), w time (s)
    float4 grid;     // x cell size (m), y 1/cell, z grid width (cells), w grid height (cells)
    uint4 counts;    // x capacity, y cpu spawn count, z frame index, w substep index
    float4 drop0;    // x evaporation (uL/s/mm), y trail film deposit (um), z landing time (s), w droplets left per mm of contact radius
    float4 drop1;    // x min volume, y max volume, z merge distance factor, w pin noise amplitude
    float4 drop2;    // x pin noise scale (1/m), y film->wetness scale (1/um), z film sweep-up rate, w gpu spawn count
    float4 force0;   // gravity.xy, inertial.xy (m/s^2)
    float4 force1;   // glass size.xy (m), stagnation.xy (normalised)
    float4 force2;   // face extent.xy, air tangential.xy (m/s)
    float4 force3;   // air speed, edge speed max, boundary-layer factor, attached blend
    float4 force4;   // surface tension, retention k, hysteresis, wind drag k
    float4 force5;   // friction beta, stop ratio, rewet gain, vibration
    float4 force6;   // contact angle (rad), relax time, max speed, faces the oncoming air (1 windshield, 0 side window)
    float4 wiperA[4]; // pivot.x, pivot.y, blade length, inner radius (m)
    float4 wiperB[4]; // previous angle, current angle (rad), enabled, w 1: angles of the game's own blade tracked on the GPU
                      // this frame (g_wiperState, shaders/wiper.hlsl) instead of x, y, z
    float4 wiperC;    // x wiper count, y residual film on near-dry glass (um), z more of it where the edge pushed water (um, times
                      // WaterAhead), w index of the last substep this frame
    float4 wiperD[4]; // x the blade's offset beside its arm's line (m, left of the blade's direction): a point of the blade at
                      // radius r from the pivot lies asin(x / r) beyond the blade angle; y 1: the arm was measured on the
                      // game's blades (a parked blade clears the glass it covers); z the park angle (rad); w the length
                      // of blade each carried drop gathers the wiped film from (m)
    float4 field0;    // x film evaporation (um/s), y micro decay (1/s), z micro deposit (density/s), w film deposit (um/s)
    float4 field1;    // x nucleation threshold (um), y film drain speed (m/s), z cover factor, w trail lifetime
    float4 field2;    // x field width (texels), y field height, z rain on (0/1), w micro scale
    // A worn blade (src/simulation/blade_wear.h): x its stick-slip on near-dry glass (0..1, shaders/common/streaks.hlsli
    // ChatterSkip), y the truck's seed (uint bits). (wiperC.y and z hold its residual film, wiperA.z its tip's reach.)
    // z: the gate on the film's beading as the pane's drops fill its capacity (shaders/fields.hlsl). w 1: this frame's sweep wipes
    // the fan in one go - the water it meets is gone, not carried (the rear window's wiper back in the picture, shaders/sim.hlsl).
    float4 wiperE;
    // The screen the water is drawn for (PSResolveHeight): x the px of refraction offset per unit of the water surface's slope - (n - 1)
    // times the composite's focal length in px times Refraction, from the last frame drawn; 0 until one is: the resolve then evaluates
    // every wave kind (common/sheet_surface.hlsli SheetDraws) -; y, z, w 0.
    float4 view;
    // Per arm (wiperA): a pantograph's (common/arm_space.hlsli): x the radius its blade's middle runs on about the pivot (m; 0: a plain
    // arm), y the blade's direction (rad), z the arm space's shift (wiperA.z and w are its radii there), w 0.
    float4 wiperP[4];
};

// ---- the water sheet (b1 of shaders/sheet.hlsl, solver v2): a thin film of water flowing on the glass - the spray a vehicle
// passing the other way throws (src/simulation/spray_model.h), drawn into the water surface (shaders/splat.hlsl PSResolveHeight).
// One upload a frame: the events pass and every substep of the frame read the same values (the substep index comes from b2).
// The spray's hit (common/sheet_deposit.hlsli): its flux with the pass's pattern, and the slaps.
RR_CONST uint kSheetSlaps = 4u;
struct SheetConstants {
    float4 size;    // x, y cells; z, w a cell's size on the glass (m)
    float4 step;    // x dt of a substep (s; past the step cap less than the frame over the substeps: slow motion), y the frame's
                    // dt (s), z substeps this frame, w field texels per cell along each axis (the grid ratio, an integer)
    float4 flow;    // x |g| (m/s^2): gravity across the glass is sqrt(|g|^2 - |g_t|^2); y the waves' gain on the air's shear (the
                    // skin friction grows 1 + y times toward 0.3 mm; 0: none); z, w the spray's shear on the film (Pa, glass x, y:
                    // rho_w F v_t of the water arriving, the frame's mean over the glass, at most kSheetSprayShearCap)
    float4 events;  // x beads (and shed drops) this frame may make (the spawn budget), y a seed (uint bits) of this frame, z the
                    // pane's seed of the glass maps (uint bits), w the isolated cells that may bead when the budget is 0 (a few,
                    // while the pane's drops leave room: an isolated cell is a drop already, and nothing else moves it)
    float4 deposit; // the spray's flux: x its mean over the glass (mm/s, the dose gain in; once the sweep has crossed it), y the
                    // splash's share of it (0..1: its drops strike and churn the water, the mist's do not - the turbidity,
                    // common/sheet_deposit.hlsli SprayTurbidity), z the near side along x (-1 left, +1 right, 0 none: no side factor,
                    // no sweep), w the pattern's seed (uint bits: the pass's, per pane)
    float4 pattern; // xy the way the spray runs along the glass (unit, glass x, y), which the pattern is drawn out along; z the
                    // sweep's front at the frame's end and w at its start (m from the near edge; kSprayNoSweep: no sweep)
    float4 breakup; // x a seed (uint bits) for the ledger's rounding; y the ridge depth over which a head over dry glass sheds as a
                    // drop (m, 0: none), z what it keeps (m); w slaps this frame
    float4 slap[8]; // two rows per slap: xy its centre (glass, m), z its semi-axis along its way, w across it (m); then xy its way
                    // (unit, glass), z its depth inside (mm), w its seed (uint bits, the torn edge)
    float4 inject;  // a test deposit (SimOverrides::sheetInject): x0, y0, x1, y1 of its rectangle or ellipse (glass, m)
    float4 inject2; // x the depth it lays this frame (mm), y 1 an ellipse, 0 a rectangle, z 1 when there is one, w 0
    float4 control; // x 1: this frame's events pass hands all the water to the film and lays, takes and makes nothing (the solver
                    // stops: the sheet has drained to a still residue, or its time is up); y the glass's top edge (m, glass y)
                    // above which nothing is laid (a lowered window), the pane's height or more: none; z 1: this frame's events pass
                    // gathers compact bodies and corner contacts (kSheetGatherHz times a second, RunSheet); w what the blades'
                    // load does with what it makes no drop of (CSSheetWipeEmit): 0 it rides on ahead of the blade in the sheet (the
                    // source, which the next frame's events pass lays), with the carried drops' spill taken back; 1 it drains down to
                    // the smallest drop instead of waiting for 1 uL a bin - the solver is not running (it stops this frame, or idles
                    // while the load still holds water) -; 2 it waits in its bin (a test's A/B, SimOverrides::sheetWipeHold); 3 it
                    // rides on, the spill not taken back (a test's A/B, SimOverrides::sheetWipeSpill false)
    float4 limits;  // x the drops the blades may throw off at their strokes' ends this frame (CSSheetWipeEmit; common/sheet_wipe.hlsli
                    // kWipeThrowAllowance while the pane's drops leave room, else 0); y the deepest water the frame's step rule stepped for
                    // (mm: the ledger's deepest cell and every layer laid since), which a joining drop does not raise the sheet past
                    // (CSSheetAbsorb; common/sheet_flux.hlsli SheetJoinFootprintMm); z the depth (m) under which no cell can reach the
                    // Courant cap in this frame's substep (CSSheetStep; common/sheet_flux.hlsli SheetCourantSafeDepth); w the share of the
                    // rain's film (SimConstants.field0.w) that arrives as drops striking the water (0..1: the rain over the particle
                    // budget and its impact sheets' water; the rest is mist): over the drawn sheet the events pass counts it as impacts
};
// b2 of the sheet's substep pass: which substep of the frame this dispatch is (x; the frame's count is SheetConstants.step.z).
// The host keeps one immutable buffer per index, so a frame uploads its constants once.
struct SheetSubstep {
    uint4 index;
};

// ---- the water sheet's ledger (u1 of shaders/sheet.hlsl, one per pane): a RWByteAddressBuffer of kSheetLedgerWords uint,
// cleared before the pane's sheet work every frame and read back a few frames later (RainSystem::Impl::ReadSheetLedger).
// Volumes are integer nanolitres (1 nL = 1e-12 m^3), counts are plain. The kernel fills the words it knows; the rest stay 0.
// The water balance at every reading: deposited + absorbed + wipe returned = in the sheet + this frame's wipe returned + out + film +
// beads + shed + wiped, and what went into the blades' load - what they wiped off the sheet and what their carried drops spilled
// while the sheet runs - = their bow wave's drops + what rode on ahead of them in the sheet + what waits in their load: wiped + wipe
// spill in = wipe emitted + wipe returned + wipe held (the state after the frame's emission). This frame's wipe returned is on its way
// to the sheet (the source the next frame's events pass lays): a state as well as a flow.
RR_CONST uint kSheetLedgerWords = 39u;
RR_CONST uint kLedgerVolume = 0u;    // water in the sheet (nL), after the frame's last substep
RR_CONST uint kLedgerMaxDepth = 1u;  // greatest depth (um), after the last substep
RR_CONST uint kLedgerWetCells = 2u;  // wet cells, after the last substep
RR_CONST uint kLedgerMaxRate = 3u;   // greatest characteristic rate (1/s, asuint of a float), over the substeps
RR_CONST uint kLedgerDeposited = 4u; // laid on the sheet this frame (nL): the spray's flux, its slaps and a test deposit
RR_CONST uint kLedgerAbsorbed = 5u;  // taken from drops (nL)
RR_CONST uint kLedgerToFilm = 6u;    // handed to the water film (nL)
RR_CONST uint kLedgerBeads = 7u;     // drops the sheet made (count): beads and shed drops
RR_CONST uint kLedgerBeadVol = 8u;   // beads spawned (nL)
RR_CONST uint kLedgerShed = 9u;      // shed from ridges into drops (nL)
RR_CONST uint kLedgerWiped = 10u;    // taken by a blade (nL): what went into the blades' load (common/sheet_wipe.hlsli)
RR_CONST uint kLedgerOut = 11u;      // out over the glass edges (nL)
RR_CONST uint kLedgerBudget = 12u;   // spawn budget counter: the cells that would have made a drop (beads and sheds), in the budget or not
RR_CONST uint kLedgerClamped = 13u;  // made by a max(.., 0) clamp (nL); must stay 0
RR_CONST uint kLedgerSteps = 14u;    // substeps run (the host writes it when it reads the ledger)
RR_CONST uint kLedgerDepositNear = 15u; // of word 4, the spray's water laid on the pane's near half (nL; 0 with no near side)
RR_CONST uint kLedgerWipeEmitted = 16u; // the blades' load made into bow-wave drops this frame (nL; shaders/sheet.hlsl CSSheetWipeEmit)
RR_CONST uint kLedgerWipeDrops = 17u;   // those drops (count)
RR_CONST uint kLedgerWipeHeld = 18u;    // what waits in the blades' load after the frame's emission (nL): the state, not a flow
RR_CONST uint kLedgerWipeRefused = 19u; // bins that held enough for a drop but the spawn budget refused it (count)
RR_CONST uint kLedgerWipeReturned = 20u; // the blades' load put back into the sheet ahead of them, through the source (nL): the next
                                         // frame's events pass lays it (summed as a flow; this frame's is also the water on its way)
RR_CONST uint kLedgerWipeSpillIn = 21u;  // what the drops' bow-wave load cap spilled, taken into the blades' load (nL; while the sheet
                                         // runs, shaders/sim.hlsl and common/streaks.hlsli kWipeSpillOffset): water from the drops

// The glass edges the water ran off, one word each (word 11 is their sum): left and right feed the door window on that side, the top
// is lost over the roof, the bottom goes onto the cowl (RainSystem::Impl, src/simulation/edge_runoff.h). Left is the glass's x < 0, as the
// drops' runoff counts it. The two moments give the height it left at: nL x cm up the glass, summed, so that moment / volume is the
// mean height (the host clamps it: past 4.29e9 the word wraps, which only spoils the height).
RR_CONST uint kLedgerOutLeft = 22u;       // out over the left edge (nL)
RR_CONST uint kLedgerOutRight = 23u;      // out over the right edge (nL)
RR_CONST uint kLedgerOutTop = 24u;        // out over the top edge (nL)
RR_CONST uint kLedgerOutBottom = 25u;     // out over the bottom edge (nL)
RR_CONST uint kLedgerOutLeftMoment = 26u;  // nL x cm of height, of word 22
RR_CONST uint kLedgerOutRightMoment = 27u; // nL x cm of height, of word 23
// The 16 x 16-cell tiles the frame's substeps ran on (shaders/sheet.hlsl CSSheetTiles: those water can reach this frame; count, the
// frame's state, 0 on a frame without substeps).
RR_CONST uint kLedgerActiveTiles = 28u;
// What a remap of the pane (shaders/remap.hlsl: a calibration's refined plane, a door window lowered or raised) took off the glass
// (nL): out of the sheet as word 11 is, but over no edge the water could be followed from - word 11 stays the four edges' sum, and
// nothing of this is laid on a door window. All the water out is word 11 plus this.
RR_CONST uint kLedgerRemapOut = 29u;
// Of word 20, what rode on past the glass's edge this frame (nL; shaders/sheet.hlsl CSSheetWipeEmit): the bow wave pushed off the glass,
// which nothing will lay - out at once, so it is also in word 11 and its edge's word (with the left and right edges' moments). The
// water on its way to the sheet (the state) is word 20 less this.
RR_CONST uint kLedgerWipeRodeOff = 30u;
// Of word 16, what the blades threw off as drops where they turned back or stood (nL; CSSheetWipeEmit, common/sheet_wipe.hlsli
// kWipeThrowDrops): the bow wave the line at a stroke's end could not take.
RR_CONST uint kLedgerWipeThrown = 31u;
// Of word 5, the drops that joined the sheet once nothing was laid on it any more (nL; shaders/sheet.hlsl CSSheetAbsorb): they coalesce
// with the sheet they land on and their water runs off with it at once - out of the sheet as word 11 is, over no edge followed (word 11
// stays the four edges' sum). All the water out is word 11 plus word 29 plus this.
RR_CONST uint kLedgerJoinRunOff = 32u;
// The rate the substeps really moved the water at (1/s, asuint of a float, the greatest over the frame's substeps, a state like word 3):
// each cell's characteristic rate, held to kSheetCourantCap over the substep where the Courant cap works (shaders/sheet.hlsl CSSheetStep;
// common/sheet_flux.hlsli SheetCourantFactor). Times the substep, the Courant number the frame met; word 3 times it, the one the frame
// would have met without the cap.
RR_CONST uint kLedgerRealizedRate = 33u;
// The cells the Courant cap held after a substep, summed over the frame's substeps (count; a flow).
RR_CONST uint kLedgerCourantCapped = 34u;
// Of word 5, the rain's film water (SimConstants.field0.w: the rain the drops do not carry) that fell on the drawn sheet and joined it
// (nL; shaders/sheet.hlsl CSSheetEvents): into the sheet while water is laid on it, else run off with it at once (then in word 32 too).
RR_CONST uint kLedgerRainFilm = 35u;
// The cells a dewetting hole covers after the frame's events pass (count, a state: common/sheet_flux.hlsli SheetHole).
RR_CONST uint kLedgerHoleCells = 36u;
// The holes the frame opened: raindrops striking a thin film, and the glass's defects (count; a flow).
RR_CONST uint kLedgerHoleNuclei = 37u;
// What the blades' bow waves could not hold and sent off their ends this frame (nL; shaders/sheet.hlsl CSSheetWipeEmit, common/sheet_wipe.hlsli
// kWipeBowUlPerMm): as runners (in word 16), past the glass's edge (in words 20, 30, 11 and its edge's word) or riding on in the sheet past
// the blade's end (in word 20). A flow.
RR_CONST uint kLedgerWipeOverflow = 38u;

// The condensation inside the cabin's glass (src/simulation/cabin_fog.h): each pane's cells, kFogCellsU across by kFogCellsV up, in
// one texture, the panes one above the other (kFogPaneRows of them), a pane's bottom row first.
RR_CONST uint kFogCellsU = 48u;
RR_CONST uint kFogCellsV = 24u;
RR_CONST uint kFogPaneRows = 11u;
// The pane slots the composite knows (sim::kPaneSlots: the calibration's nine and the two salon windows of 2026-11-12).
RR_CONST uint kPaneSlotsK = 11u;

// ---- composite constants (b0 of the composite pass)
struct CompositeConstants {
    float4 homography0;  // rows of the screen(NDC)->glass homography: u = dot(row0, X)/dot(row2, X)
    float4 homography1;
    float4 homography2;  // .w = n.P0 (numerator of the glass view depth: z = n.P0 / dot(row2, X))
    float4 screen;       // x width, y height, z 1/width, w 1/height
    float4 depth;        // x near, y far, z reversed (1/0), w depth valid
    float4 glass;        // x width, y height, z visibility (fade), w debug view
    float4 optics;       // x refraction, y distortion, z reflection, w specular
    float4 optics2;      // x wet glass haze, y night glare, z 1: write sRGB-encoded values (a plain view of an 8-bit picture), w micro strength
    float4 proj;         // x tan(fovX/2), y tan(fovY/2), z depth tolerance (m), w time
    float4 depthRect;    // x,y uv scale of the depth copy (subrect), z,w uv offset
    float4 optics3;      // x focus blur radius on the glass (m), y height-map texel (m), z height-map mip count, w taps per pixel
    float4 view;         // x cabin depth (m): nearer surfaces never carry water, y texel aspect (angular width / height),
                         // z game glass buffer valid (1/0), w pane test: 1 the game glass must belong to this pane, 0 water
                         // on the game glass only, -1 the game glass does not shape this pane's water (depth mask)
    float4 panePlane[11]; // view-space planes of the simulated panes (xyz unit normal, w offset): a game-glass pixel
                         // belongs to the pane whose plane is nearest to it
    float4 paneInfo;     // x this pane's slot in panePlane, y planes in use, z farthest assignment (m), w sample the window
                         // position (side windows: 1/0)
    float4 depth2;       // the scene depth's two projections: x cabin near (projection depth x view depth), y cabin
                         // viewport depth minimum, z, w world viewport depth range (the main camera's near is depth.x)
    float4 track;        // x record the wiper contact map (windshield pass: 1/0), y contact reach beyond the glass (m),
                         // z, w contact map size (texels)
    float4 style;        // x lens blur (mip levels), y water smoothness (x contact radius), z edge softness, w contact angle (rad)
    float4 paneU[11];     // per pane slot, view space: xyz the pane's u axis (along its width), w its offset (dot with the
    float4 paneV[11];     // pane's origin, the glass's bottom centre); paneV: the v axis (up the glass), same layout
    float4 paneRect[11];  // per pane slot: x half width, y height (m): a glass point at (u, v) belongs to the pane's rectangle;
                         // z 1: the windshield; w how far off its plane glass may lie and still be its glass (m)
    // The game's own camera this frame (shaders/composite.hlsl CameraCorrection): its windshield pane's view matrix,
    // copied at its drop draw, against the same pane seen from the modelled camera the planes above come from.
    float4 gameView;     // x bit k: drop-draw slot k was copied this frame, y 1: correct, 2: correct, with camHold for a frame
                         // without a copy; z, w the windshield pane's half size. y 3 (the cabin draw's camera): x its first
                         // register, z 1: its field of view too (composite.hlsl FovTan)
    float4 modelPane[3]; // the game's windshield pane in the modelled camera's view space: origin, x axis, y axis (xyz)
    float4 camHold[3];   // the game's view to the modelled one, measured a few frames ago (rows of R in xyz, t in w):
                         // p_model = R p_game + t, for frames the game draws no drops in
    // The lines of water the windshield's blades leave (shaders/composite.hlsl WiperStreaks, from the wipe record).
    float4 wipeArm[4];   // per arm: pivot xy (glass space, m), z the blade's offset beside its arm's line (m), w its park angle (rad)
    float4 wipe;         // x the blades' wear (Wipers.Residue and the cabin's wear: 0 new .. 1 worn, src/simulation/blade_wear.h),
                         // y the truck's seed (uint bits), z film evaporation (um/s), w 1: the record is bound (the windshield's pass)
    float4 blade;        // x share of the glass's pit sites that keep a droplet after a pass (PitAt), y the cabin's damage
                         // as the blades feel it (0..1: a worn edge's smear), z, w the residual film a pass leaves (um: z on
                         // near-dry glass, w more of it per WaterAhead)
    // A door window's water riding with its glass (src/graphics/rain_system.cpp ShiftWindowWater): the film field and the sheet move by
    // whole rows of their grids, the rest of the move is drawn here, where they are read.
    float4 window;       // x the field's move not made in rows (m, + down the glass), y the sheet's, z the water's whole move since the
                         // pane's start (m, + down; the droplets' cells ride with it), w a lowered door window's glass top as
                         // the water follows it (m above the pane's bottom; 1000 and more: no cut)
    float4 paneLowered;  // x, y: the left and the right door window's glass top as the water follows it (m above the pane's
                         // bottom) while it is lowered; 1000 and more: closed. For every pass: no pane takes the glass the
                         // game leaves in a lowered window's opening (NearestPane)
    float4 windowShape[8]; // a door window, per column of the pane (32 across, sim::kWindowMapU): how far the pane's own top edge
                           // lies above (+) the followed top there (m) - the closed glass's top edge, which the lowered pane keeps
    float4 fog;          // the condensation inside this pane's glass (shaders/composite.hlsl FogCells): x how strongly it is drawn
                         // (the setting; 0: none on this pane, its texture not bound), y the pane's place in that texture (0..5),
                         // z how far its glass is lowered this frame, as a share of the pane's height (the cells, the clouds and
                         // the rim are the glass's own), w above where a lowered door window's veil is cut (m above the pane's
                         // bottom; 1000 and more: no cut) - both by the newest readings of the glass, not by the top the water
                         // follows (window.w)
    float4 fogPane[11];   // per pane slot, for the glass beside a pane's rectangle (PSFogRest): x the pane's place in the
                         // condensation's texture, y 1: it holds condensation, z its glass's drop (as fog.z)
    float4 declared;     // glass the game declares on this pane's plane and its model does not draw (a rain pane of the vehicle's
                         // definition with no glass in it: the Crown Victoria's rear door window): its rectangle in the pane's
                         // coordinates, x from..to (x, y; m from the pane's middle) and y from..to (z, w; m above its bottom);
                         // y <= x: none. The outside seen through it is this pane's glass (shaders/composite.hlsl PSComposite)
    float4 viewRef;      // x 1: a side view of a picture of several (src/graphics/rain_system.cpp, Compose): the light of the whole
                         // outside the condensation takes (shaders/composite.hlsl FogLight) is the main view's picture's (t14), so
                         // the veil's tone runs on across the views - each view's own picture held its own outside (the middle one
                         // the bright road ahead, a side one dark trees), and the veil changed tone at the seams (session s168c);
                         // y, z 1: a view beside it on the left / right (t23, t24, CleanTap); w bits 1 left, 2 right: that view's
                         // lamps' map at t32 / t33 (LightsTap, LightsAboveTap; PSLights measures a side view's lamps by the main
                         // view's light then) - 2026-11-17, the sparks and halos cut at the seams
    float4 wipeBlade[4]; // the windshield's pass, per arm (wipeArm): x the blade's inner end, y its tip (m from the pivot), z 1: the arm is
                         // in use - with g_wiperState (t15), where the blades and arms lie this frame (shaders/composite.hlsl NearWiper)
    float4 wipePanto[4]; // per arm: a pantograph's (SimConstants::wiperP; wipeBlade x, y are radii of its arm space), x 0: a plain arm
    float4 windowNow;    // a door window's pass in the main view, in m above the pane's bottom (at most the top the pane leaves the glass):
                         // x the glass's top as the follower has it (the water lies by it), y 1: its glass's top read on the GPU this frame is
                         // bound (t16, shaders/window_top.hlsl), z the closed glass's top learnt from the frame, w the prompt top the
                         // condensation's cells ride with
    float4 cabinReach;   // x the farthest the cabin's glass lies from the eye (m; 3 below that: shaders/composite.hlsl kMaxCabinGlass) - a
                         // bus's salon windows run 10 m back (2026-11-12); y how far the windshield's glass at its ends leaves its plane
                         // (m, measured; below paneInfo.z that: composite.hlsl EndReach); z how far toward the cabin the
                         // windshield takes glass past its plane's reach where it runs on to its own glass (m; 0: off -
                         // composite.hlsl WindshieldLinked, since 2026-11-15); w 0
    // Per door window (left, right; since 2026-11-12): the mask of its glass that slides inside fixed glass, learnt from the game's own
    // drops (t17, t18; composite.hlsl OffSlidingGlass; src/simulation/door_mask.h). doorMask: x the window's slot in these panes (-1:
    // none), y, z the game pane's ends along the window pane's glass x (m), w 1: the mask's u runs against that x. doorMaskV: x the
    // pane's top with the glass closed (glass y, m), y its height (m), z 1: the mask's v runs up the glass (0: down from its top), w
    // 1: the glass of the window's rectangle outside the game pane's is fixed glass too
    float4 doorMask[2];
    float4 doorMaskV[2];
    float4 doorMaskT[2]; // x the glass's travel below its closed place this frame (m): the mask moved by it is the lowered glass's outline;
                         // y its move along the window pane's glass x (m: a glass that goes down and to a side); z 1: the mask is the
                         // game's own of the engine's pane of this glass, and the travel the engine's (composite.hlsl EngineDoorGlass):
                         // the pane's water and condensation lie on the CLOSED glass and nothing of them moves in the simulation - the
                         // glass that opens shows the water of its own points, the fixed glass beside it its own, the opening none;
                         // w 1: that fixed glass stays this pane's (a truck's vent window; a bus's has a pane of its own)
    float4 perf;         // x: parts of the composite left out, for timing them (bits, SimOverrides::perfMask; 0 in play); y: scene pixels
                         // to one of the picture's; z 1: the windshield's water on the flat of its pane (SimOverrides::flatWater;
                         // composite.hlsl FlatWater); w 1: this view's windshield pass counts its glass past its simulated rectangle
                         // into u1 (src/simulation/glass_margins.h MarginCounts)
    float4 fogAmbient;   // rgb: the light the condensation's droplets scatter (composite.hlsl FogLight) - the cabin-free picture's average
                         // over the last seconds (RainSystem::Impl::ReadFogAmbient), the same for every view; w 1 when known
    // A pane's pass laid over the picture by the game's own camera (shaders/composite.hlsl VSPaneBox, 2026-11-14): the box its glass
    // may lie in - the pane's rectangle with its margins, as deep as glass may leave its plane - in the interior model, whose
    // matrix of this frame the vertex shader reads beside gameView's registers. The pass covers that box's place in the picture,
    // where a scissor laid by the processor's camera covered where the box had been a few frames before.
    float4 boxCentre;    // xyz the box's centre (interior model, m); w 1: the pass is drawn as that box's rectangle (0: the whole
                         // picture and the scissor)
    float4 boxU;         // xyz the pane's across axis times the box's half width
    float4 boxV;         // xyz its up axis times the box's half height
    float4 boxN;         // xyz its normal times the box's half depth; w a margin round the rectangle (NDC)
    // The engine's own wiper blades in this picture (the windshield's pass; the game's memory, RainSystem::Impl::ReadEngineBlades):
    // engineWipers.x how many (0: none known - the veil goes by the water's glass alone), engineBlade[k]: the blade's two ends in
    // glass space (xy, zw; m). What lies right outside the glass along them and along the line from each arm's pivot (wipeArm) to
    // its blade's middle is the wiper: the condensation inside the glass veils it (shaders/composite.hlsl NearEngineWiper).
    // engineWipers.y 1: the blades have stood for a second (the cabin's things are learnt right up to a standing blade's line).
    float4 engineWipers;
    float4 engineBlade[4];
    float4 windowCut;    // a door window's pass. x 1: the vehicle's model leaves no rim of glass above its lowered glass
                         // (RainSystem::Impl::PaneSim::windowRim): the lowered glass's outline is the game's glass as drawn - no cut
                         // by the closed top edge's shape, none at the pane's sides. 0: both cuts, as a model with a rim needs them.
                         // y 1: a sliding glass with a mask (doorMask) is cut by its own moved outline alone, rim or not
    float4 paneDepth;    // the windshield under a pane with the game's own depth texture (t19; composite.hlsl WindshieldGlassOff; src/
                         // graphics/rain_system.cpp UpdateEngineWindshield): x the texture's range (m; 0: none - the glass is taken
                         // by its distance from the pane's plane, as before), y 1: the texture's u runs against the pane's glass x,
                         // z how far the simulation's plane was moved out from the engine's pane to lie in the glass's middle (m):
                         // the glass at pane point q lies texture(q) * x - z beyond the plane
    float4 simMargin;    // the windshield's simulated rectangle past its pane's own (paneRect of slot 0; sim::GlassMargins): x at each
                         // side, y at the top (m). The windshield's own pass has that rectangle in `glass`; the rest pass lays the
                         // windshield's condensation cells by it (composite.hlsl PSFogRest)
    // The Contact debug view's overlay of the engine's wiper blades (the windshield's pass; 2026-11-14 night, measuring which of the
    // engine's readings the picture shows): debugBladeFed[k] the blade the sweep is fed with this frame (glass space, xy and zw its
    // two ends), debugBladeHook[k] the blade as the engine's memory holds it right now, at this pass; debugWipers.x how many (0: none).
    float4 debugBladeFed[4];
    float4 debugBladeHook[4];
    float4 debugWipers;
    // The rain's film drawn as water (shaders/composite.hlsl, common/film_relief.hlsli; the design notes stage A1).
    // film.x how strongly its relief bends the view (0: not drawn - the default until the user has judged it; SimOverrides::filmRelief),
    // y the rain's impacts on this pane (a square metre a second), z how far the film's ripples have run (mm, wrapped at 100 m);
    // film2.xy the unit direction they run in on this pane (gravity along the glass and the air's shear).
    // Tests only (SimOverrides::filmTune, each 1 as built but the sixth): film.w the ripples' slope times this, film2.z their crests'
    // spacing, film2.w the craters' depth, film3.x how much the relief squeezes the view, film3.y the film's depth as the relief
    // takes it, film3.z the most a pixel is squeezed (pixels of scene, 64 as built), film3.w the rain's impacts, film4.x the ripple
    // trains' turns off the flow, film4.y how long their crests are across it, film4.z the speed of their groups.
    float4 film;
    float4 film2;
    float4 film3;
    float4 film4;
    // The water's look (shaders/composite.hlsl; the design notes, the rebuild after the reference look, 2026-11-15).
    // look.x: 0 the look until then (drops as lenses in a defocused disc, the cabin's dark on their rims), 1 the new one - every
    // water of the pane as one surface, its normal from the map's smoothed level, bent, mirrored and lit as one material
    // (SimOverrides::look; the composite's own variants draw it, composite_look*.hlsl - the plugin picks the shader by look.x).
    // look.yzw and lookA..lookD: that material's numbers (SimOverrides::lookTune, in the order of composite.hlsl's LookNumbers),
    // carried here so that they are settled on the bench before they are built in.
    float4 look;
    float4 lookA;
    float4 lookB;
    float4 lookC;
    float4 lookD;
    float4 lookE;
    float4 lookF;
    float4 lookG;
    float4 lookH;
    float4 fxLook2; // the reference water's look, round 10: x the glass's wet memory (1 while it rains, fading over a minute and a half
                    // after: the micro droplets a drying film beads into stay that long - since round 11 the micro map, t31, holds
                    // them, and x only brings round 10's back for an A/B, perf mask 262144); y how dark it is outside by the game's
                    // clock (round 10b, sim::NightShare: the fine droplets' halo round the lamps only in the dark); zw 0
    // What the reference water's worn blades left on this pane (round 10; common/fxw_wear.hlsli, composite.hlsl FxWearHere, the traces
    // map at t29 and the blades' strokes at t30): the pane's own arms as its blades' map took them (the windshield's or the rear
    // window's; RainSystem::Impl::FxWearArms) - fxWearArm: xy the pivot (glass space, m), z the blade's offset beside its arm's line, w
    // its park angle; fxWearBlade: x the inner end, y the tip of the whole rubber (m in arm space), z 1: in use, w the arm's salt;
    // fxWearPanto: a pantograph's (SimConstants::wiperP) -, fxWear: x the claws' low pressure, y a torn piece, z the quality (0 Low ..
    // 4 Experimental), w the time modulo kFxTracesPeriod (s); fxWear2: x the softening of the view behind a smear (A/B only, 0), y the light a
// smear's bands scatter (kFxSmearHaze unless a test sets it), z the wear's share of its film (its rubber's bands; the residue's share is an even band: FxSmearProfileMix), w 0.
    // (the damage, the defect share and the truck's seed: blade.y, wipe.x, wipe.y)
    float4 fxWearArm[4];
    float4 fxWearBlade[4];
    float4 fxWearPanto[4];
    float4 fxWear;
    float4 fxWear2;
    // The reference water's ride with a followed door window's glass (2026-11-17; sim::FxWindowRide, composite.hlsl FxLook and
    // FxMicroDots), m + down the glass: x its move not made yet (the maps are read that much higher), y its whole move made (within
    // +-26 m: the micro droplets' cells ride with it), z its thick water's move not made yet past the rest's; w 0. All 0 elsewhere.
    float4 fxWindow;
    // The reference water worked out on a smaller picture (src/simulation/water_resolution.h; 2026-11-17, the presets that did not
    // change its cost): x 1: the panes' passes write the change the water makes - the pixel's colour less the picture's, as written
    // to the target - and in w the inverse of the scene's view depth there (shaders/composite.hlsl PSComposite), y the scale on each
    // side, z unused, w unused. 0 everywhere else, and in PSLowResolve, which brings the change up to the output.
    float4 lowRes;
    // The road dust on the windshield and the washer (src/simulation/glass_dirt.h; composite.hlsl PSDirt): dirt0: x the dust's
    // level (0..1), y its level at the washer's last press, z that press's time (s, proj.w's clock; < 0: none), w the level at the
    // press before; dirt1: x that press's time (< 0: none), y 1: the water comes from the blades, 0: from the glass's foot.
    float4 dirt0;
    float4 dirt1; // z: the dust's strength (opacity multiplier), w: the insects (0..1)
    float4 dirt2; // x: insects at the last press, y: the crack (0: none, else its shape), z: insects at the press before
    // The washer's blades in this picture, for its spray and the water pushed along: each blade's two ends (glass space, xy and zw),
    // washWay: for each the side it is moving to (+1: left of the line from the first end to the second, -1: right, 0: standing);
    // dirt2.w: how many.
    float4 washBlade[4];
    float4 washWay;
    // The insects' cleaning, washing by washing: x how far they are off (0..1) where a blade passed after the last washing, y the
    // same for the one before, z where they land (another after each full cleaning).
    float4 washBugs;
    // Bird droppings: x how much (0..1), y at the last press, z at the press before, w 1: the side windows get dust too.
    float4 birds;
    // x, y: how far the droppings are off where a blade passed after the last washing and after the one before; z where they land.
    float4 birdWash;
};

// ---- wiper tracker constants (b0 of shaders/wiper.hlsl)
struct WiperTrackConstants {
    float4 arm[4]; // per arm: pivot (glass space, m), blade tip radius, blade inner radius (m)
    float4 armD[4]; // per arm: x the blade's offset beside the arm's line (m), y partner arm (the nearest of the same
                    // linkage: same stroke direction) whose turn it borrows when its own blade is lost, -1 none; z, w the
                    // stroke it was measured through (blade angles, rad; z = w: not known)
    float4 glass;  // x width, y height (m), z arms, w frame time (s)
    float4 map;    // x, y contact map size (texels), z static-contact learning rate per frame, w texels that make a blade
    // The game's own blades (CSGameBlades): the constants of its drop draws copied this frame, one 64-register slot per
    // draw. x bit k: slot k was copied this frame; y 1: the arms were fed from them last frame too (the sweep goes on);
    // z, w the windshield pane's half size (m) that tells its slot.
    float4 game;
    float4 gameMapU; // the game's pane -> glass space: u = dot(xy, p) + z
    float4 gameMapV; // v = dot(xy, p) + z
    // Where the water simulated now is drawn, for the game's blades (CSGameBlades; read this frame): x how far the blade
    // drawn lies from the game's along the stroke (rad, negative: behind; sim::DrawnBladeOffset), y the blade's turn rate
    // (rad/s) below which that offset fades out toward a reversal, z 1: drawn next frame, before the HUD (the blade a
    // frame's turn further on), 0: this frame, at Present. The depth tracker (CSWiperAngles) always leads by a frame.
    float4 drawn;
    float4 park;   // per arm: the blade angle it parks at (rad), the end of its stroke its first move leaves from
    // A windshield in two halves (the Peterbilt 389; src/simulation/game_blades.h): `game` and `gameMapU/V` are the left half's
    // and feed arm 0 with its one blade, the right half feeds arm 1. gameSplit: x 1: in two halves, y 1: the right half is
    // placed, z 1: the views below are this frame's. gameViewA/B: where each half's centre lies in this frame's view (the
    // game's: x right, y up, -z forward), which tells their slots apart when only one of them is drawn. gameHalfB: the right
    // half's half size (m). gameMapU2/V2: its pane -> glass space.
    // gameSplit.w 1: the pass runs for a pane no tracker follows (the rear window's wiper, a state of its own): a blade the game's
    // constants do not give this frame is off, where the windshield's falls back on the tracker's.
    float4 gameSplit;
    float4 gameViewA;
    float4 gameViewB;
    float4 gameHalfB;
    float4 gameMapU2;
    float4 gameMapV2;
    float4 armP[4]; // per arm: a pantograph's (SimConstants::wiperP; arm z, w are radii of its arm space), x 0: a plain arm
    // The blade drawn over the stroke (sim::DrawnBladeMap; CSGameBlades puts the wall on it). Per arm (component x..w = arm 0..3):
    // drawnUse 1 the table is known; drawnAlong its lag along the stroke (rad, negative: behind - in place of drawn.x);
    // drawnLo/Hi the stroke the bins span (blade angles, rad). drawnMap[arm * 4 + k / 4][k % 4]: bin k of kDrawnBins, the blade drawn
    // minus the game's, fixed in space (rad).
    float4 drawnUse;
    float4 drawnAlong;
    float4 drawnLo;
    float4 drawnHi;
    float4 drawnMap[16];
    // The engine's own blades (the game's memory: src/telemetry/engine_glass.h, RainSystem::Impl::TrackWipers). engine.x 1: the
    // arms are fed by them this frame, not by the raindrop draws' lanes. engineBlade[arm]: xy the blade's middle in glass space
    // (m), z 1: known. They are the blades of the picture just rendered, in every frame, in rain or not, and armD.x is then the
    // blade's own offset of this frame: no lane left out while a blade stands, the frame's lead as ever (drawn.z), no offset onto
    // the blade drawn (drawn.x 0, drawnUse 0), no stroke to hold the sweep on.
    float4 engine;
    float4 engineBlade[4];
};

RR_NAMESPACE_END

#endif
