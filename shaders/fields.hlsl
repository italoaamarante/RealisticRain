// entries: cs:CSFieldUpdate=field_update cs:CSFieldClear=field_clear cs:CSWipeStrokes=wipe_strokes cs:CSDirtWipe=dirt_wipe
// Water film (um), micro-droplet density and the size of the droplets running drops left (mm) on the glass: deposition,
// drainage, evaporation, wipers, nucleation. On the windshield also where and how its blades last wiped (the wipe record).
#include "common/sim_shared.hlsli"
#include "common/arm_space.hlsli"
#include "common/random.hlsli"
#include "common/streaks.hlsli"
#include "common/rain_film.hlsli"

cbuffer SimCB : register(b0) { SimConstants C; };

Texture2D<float4> g_fieldIn : register(t0);
RWTexture2D<float4> g_fieldOut : register(u0);
AppendStructuredBuffer<SpawnRecord> g_spawnOut : register(u1);
StructuredBuffer<float4> g_wiperState : register(t1); // the game's blades tracked this frame (shaders/wiper.hlsl)
Texture2D<uint2> g_wipeIn : register(t2);             // windshield: the wipe record (common/streaks.hlsli)
StructuredBuffer<float4> g_wipeArms : register(t3);   // windshield: per arm its strokes, then its bow wave's load (CSWipeStrokes)
RWTexture2D<uint2> g_wipeOut : register(u2);
// The flowing water sheet (shaders/sheet.hlsl), whose cells each cover r x r texels of this field (an integer grid ratio, r = the
// field's width over the sheet's): t4 its state after this frame's substeps (x depth, mm), t5 the water its events pass handed to
// the film this frame (mm over the cell: film-level water, or all of it when the solver stopped; kSheetHandRain over a cell whose
// drawn sheet took this frame's rain; null when that pass did not run). Both null without a sheet.
Texture2D<float4> g_sheetIn : register(t4);
Texture2D<float> g_sheetHand : register(t5);
SamplerState g_linearClamp : register(s0);
static const float kMistCover = 0.55f; // largest share of the glass the micro droplets cover
static const float kMistMerge = 4.0f;  // 1/s: how fast a film takes up the micro droplets on it

// The sheet's hand-over over the cell under field texel `texel`, as its events pass wrote it: the depth (mm) handed to the film this
// frame, or kSheetHandRain where the drawn sheet took the rain (0 without a hand-over).
float SheetHandRaw(int2 texel, uint fieldW) {
    uint hw, hh;
    g_sheetHand.GetDimensions(hw, hh);
    if (hw == 0u) return 0.0f;
    uint r = max(fieldW / hw, 1u);
    return g_sheetHand.Load(int3(min(uint2(texel) / r, uint2(hw, hh) - 1u), 0));
}

[numthreads(8, 8, 1)]
void CSFieldClear(uint3 id : SV_DispatchThreadID) {
    if (id.x < (uint)C.field2.x && id.y < (uint)C.field2.y) g_fieldOut[id.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
}

[numthreads(8, 8, 1)]
void CSFieldUpdate(uint3 id : SV_DispatchThreadID) {
    float2 size = C.field2.xy;
    if (id.x >= (uint)size.x || id.y >= (uint)size.y) return;
    float dt = C.glass.z;
    float t = C.glass.w;
    float2 uv = (float2(id.xy) + 0.5f) / size;
    float2 p = float2((uv.x - 0.5f) * C.glass.x, (1.0f - uv.y) * C.glass.y);
    float4 here = g_fieldIn.Load(int3(id.xy, 0));
    uint frameSeed = rr_hash((uint)(t * 60.0f + 0.5f) * 2654435761u + 0x51u);

    // Thick films flow: gravity drainage (v = rho g h^2 / 3 eta) plus air shear (v = tau h / 2 eta).
    float h = here.x * 1e-6f;
    float2 g = C.force0.xy + C.force0.zw;
    float2 drain = g * (998.0f * h * h / 3e-3f);
    // The head-on air drives the film up a windshield; along a side window only the air streaming past acts.
    float2 air = C.force2.zw + float2(0.0f, C.force3.x * 0.5f * C.force6.w);
    float2 shear = air * (0.5f * 1.2f * 0.005f * length(air)) * h / 2e-3f;
    float2 vel = drain + shear;
    float speed = length(vel);
    if (speed > C.field1.y) vel *= C.field1.y / speed;
    float2 back = uv - float2(vel.x / C.glass.x, -vel.y / C.glass.y) * dt;
    float film = here.x;
    if (here.x > 3.0f) film = g_fieldIn.SampleLevel(g_linearClamp, back, 0).x;
    float micro = here.y;
    // The water the sheet handed over this frame lies on the glass as film from now on: every texel of its cell gets the cell's
    // depth, so the film gains exactly what the sheet lost (shaders/sheet.hlsl CSSheetEvents).
    float hand = SheetHandRaw(int2(id.xy), (uint)size.x);
    bool sheetTakesRain = hand < 0.0f; // kSheetHandRain
    film += 1000.0f * max(hand, 0.0f);
    // The sheet's own depth here (um), under which micro droplets merge into it as into a film.
    float sheetUm = 0.0f;
    {
        uint sw, sh;
        g_sheetIn.GetDimensions(sw, sh);
        if (sw > 0u) {
            uint r = max((uint)size.x / sw, 1u);
            sheetUm = 1000.0f * max(g_sheetIn.Load(int3(min(id.xy / r, uint2(sw, sh) - 1u), 0)).x, 0.0f);
        }
    }

    // New water from the rain (splash film and mist), patchy so the glass never looks uniformly wet (common/rain_film.hlsli). Where
    // the water sheet is drawn, its events pass took it (the rain coalesces with the sheet it lands on, booked in the sheet's ledger).
    float open = 1.0f - C.field1.z;
    if (!sheetTakesRain) film += C.field0.w * dt * RainFilmPatch(p, t) * open;
    float nm = 0.4f + 1.2f * RainValueNoise(p * 23.0f + float2(-t * 0.05f, t * 0.07f), 29u);
    // No mist lands on a film: a droplet that falls on water is part of it. Landing at the rain's rate everywhere, at speed - where
    // the windshield takes many times the water it takes parked - the mist stayed at its cap over the film however fast the film
    // took it up, the glass turned milky, and where running drops had cleared it the edge of that veil showed as a stain (the
    // user's screenshots, sessions 142b and 142e, an emulated 80 km/h).
    float onFilm = saturate((film + sheetUm - 2.0f) / 6.0f);
    micro += C.field0.z * dt * nm * open * (1.0f - micro) * (1.0f - onFilm);

    // Evaporation; a drying film breaks up into micro droplets (dewetting) before it disappears. The film dries in
    // patches (uneven thickness, air flow and glass temperature over centimetres), not as one uniform sheet.
    float patchy = 0.35f + 1.3f * RainValueNoise(p * 60.0f + float2(t * 0.02f, -t * 0.013f), 41u);
    float evaporated = min(film, C.field0.x * dt * patchy);
    film -= evaporated;
    micro += evaporated * 0.004f * C.field2.w * saturate(1.0f - film * 0.2f);
    micro *= exp(-C.field0.y * dt);
    // Droplets this dense touch and merge into drops that run off: dropwise condensation covers little more than half of the
    // glass (breath figures settle at about 55 %), never all of it. Under a film they are part of it: they merge into the water
    // around them, as the droplets running drops leave do (4 to 12 um, shaders/composite.hlsl). Kept over a film, rain at speed
    // turned the glass milky within seconds. A deep water sheet over them takes them in the same way.
    micro *= exp(-dt * kMistMerge * saturate((film + sheetUm - 4.0f) / 8.0f));
    micro = min(micro, kMistCover);

    // The droplets stay where they are (pinned, unlike the film) and shrink as the film dries, for about three times as long:
    // in rain the air is nearly saturated. A half float at 0.5 steps by 1/2048, more than a frame's loss at high frame rates:
    // dithered around that step the loss averages out instead of rounding away.
    float droplets = here.z;
    if (droplets > 0.0f) {
        float grain = exp2(floor(log2(droplets)) - 10.0f);
        droplets -= 0.08f * C.field0.x * patchy * dt + (rr_unorm(rr_hash3(id.x, id.y, frameSeed)) - 0.5f) * grain;
        if (droplets < 0.02f) droplets = 0.0f;
    }

    // The wipe record: a running drop that crossed this texel since it was wiped (the trail pass gave it that drop's seed)
    // took up the line the rubber left there.
    uint2 wipe = g_wipeIn.Load(int3(id.xy, 0));
    uint dropSeed = (uint)here.w & 1023u;
    if ((wipe.y & kWipeValid) != 0u && WipeSeed(wipe.y) != dropSeed) wipe.y |= kWipeCrossed;

    // Wipers: the swept band is cleared except for a thin residual film; the lines of water the rubber's defects leave are
    // drawn from the wipe record (shaders/composite.hlsl).
    uint wipers = (uint)C.wiperC.x;
    [loop] for (uint w = 0; w < wipers; ++w) {
        float4 wa = C.wiperA[w];
        float4 wb = C.wiperB[w];
        if (wb.w > 0.5f) {
            // The game's own blade: the sweep the tracker laid out for this frame (shaders/wiper.hlsl).
            float4 sweep = g_wiperState[4 + w];
            wb.xyz = float3(sweep.x, sweep.y, g_wiperState[w].z * sweep.w);
        }
        if (wb.z < 0.5f) continue;
        float offset = C.wiperD[w].x;
        // The blade angle that brings the blade here, and where along it (a pantograph's blade keeps its direction: its arm's space,
        // common/arm_space.hlsli).
        float rad, ang;
        if (!ArmPolar(p, wa.xy, offset, C.wiperP[w], rad, ang) || rad < wa.w || rad > wa.z) continue;
        // Within the sweep from wb.x to wb.y, measured from its start the short way round: a stroke may run across
        // +-pi (a blade parked pointing left), its ends a little outside [-pi, pi).
        float span = wb.y - wb.x;
        float into = ang - wb.x;
        into -= 6.2831853f * floor((into + 3.14159265f) / 6.2831853f);
        if (abs(span) > 1e-5f && into * span >= 0.0f && abs(into) <= abs(span)) {
            // When, which blade going which way, and how wet its edge was here: the film it wiped plus the bow wave it
            // pushed at this point of the rubber (CSWipeStrokes).
            float u = saturate((rad - wa.w) / max(wa.z - wa.w, 1e-3f)) * (float)kWipeLoadBins - 0.5f;
            float b0 = clamp(floor(u), 0.0f, (float)kWipeLoadBins - 1.0f);
            float b1 = min(b0 + 1.0f, (float)kWipeLoadBins - 1.0f);
            uint row = 4u + w * kWipeLoadBins;
            float load = max(lerp(g_wipeArms[row + (uint)b0].x, g_wipeArms[row + (uint)b1].x, saturate(u - b0)), g_wipeArms[w].z);
            float ahead = WaterAhead(film, load);
            uint stroke = (uint)g_wipeArms[w].x, dir = span > 0.0f ? 1u : 0u;
            wipe = uint2(asuint(t), PackWipe(w, dir, stroke, ahead, dropSeed));
            // A worn blade (the cabin's wear, src/simulation/blade_wear.h) leaves a film of a few micrometres, more where its
            // edge pushed water, and on near-dry glass hops over bands it does not wipe at all: their phase is counted from
            // the park angle, so no band jumps where an angle wraps (no stroke runs across the seam opposite the park).
            float fromPark = ang - C.wiperD[w].z;
            fromPark -= 6.2831853f * floor((fromPark + 3.14159265f) / 6.2831853f);
            float skip = ChatterSkip(fromPark, rad, w, stroke, dir, C.wiperE.x, ahead, asuint(C.wiperE.y));
            // The rubber's two ends do not cut the water off along a line: over the last 2 cm the wipe fades out (the wiped arcs'
            // edges read as cuts through the misted glass).
            skip = 1.0f - (1.0f - skip) * smoothstep(0.0f, 0.02f, rad - wa.w) * smoothstep(0.0f, 0.02f, wa.z - rad);
            film = lerp(min(film, C.wiperC.y + C.wiperC.z * ahead), film, skip);
            micro *= lerp(0.03f, 1.0f, skip);
            droplets *= skip;
        }
    }

    // Nucleation: a thick film beads up into drops. Each 4x4 block of texels may bead as a whole (all its threads take
    // the same decision from the block's mean film, so the water removed equals the drop created). The block grid is
    // shifted every frame, the threshold varies per block and the drop forms at a random point of the block: new drops
    // appear at random places instead of on a lattice.
    // Two bounds on how many drops the film makes (wiperE.z, the host's gate): a block tries less often as the pane's drops fill
    // its capacity (8 tries a second down to a tenth of that), and the film the water sheet hands over raises the block's
    // threshold as the rain's arrival does (C.field1.x): water fed that fast runs as a film before it beads. And no block that touches
    // a cell of drawn sheet (one whose events pass took the rain) beads: the film there is under the running sheet, and its drops stood
    // on the sheet as beads (the review's RV4-3).
    uint2 shift = uint2(frameSeed & 3u, (frameSeed >> 2u) & 3u);
    uint2 q = id.xy + shift;
    uint2 block = q >> 2u;
    uint bseed = rr_hash3(block.x, block.y, frameSeed);
    if (rr_unorm(bseed) < 1.0f - exp(-dt * 8.0f * clamp(C.wiperE.z, 0.1f, 1.0f))) {
        int2 origin = int2(block << 2u) - int2(shift);
        float sum = 0.0f, handSum = 0.0f;
        bool underSheet = false;
        [unroll] for (int by = 0; by < 4; ++by)
            [unroll] for (int bx = 0; bx < 4; ++bx) {
                int2 at = clamp(origin + int2(bx, by), int2(0, 0), int2(size) - 1);
                sum += g_fieldIn.Load(int3(at, 0)).x;
                float handAt = SheetHandRaw(at, (uint)size.x);
                handSum += max(handAt, 0.0f);
                underSheet = underSheet || handAt < 0.0f;
            }
        float avg = sum / 16.0f;
        float handUmPerS = 1000.0f * handSum / 16.0f / max(dt, 1e-4f);
        float threshold = C.field1.x * (0.7f + 0.6f * rr_unorm(rr_hash(bseed))) + 1.2f * handUmPerS;
        if (avg > threshold && !underSheet) {
            float remain = 0.5f * threshold;
            uint pick = rr_hash(bseed + 1u);
            if ((q.x & 3u) == (pick & 3u) && (q.y & 3u) == ((pick >> 2u) & 3u)) {
                float2 texelM = float2(C.glass.x / size.x, C.glass.y / size.y);
                float texelArea = texelM.x * texelM.y * 1e6f; // mm^2
                SpawnRecord r;
                r.pos = p + (float2(rr_unorm(rr_hash(pick)), rr_unorm(rr_hash(pick + 9u))) - 0.5f) * texelM;
                r.vel = float2(0.0f, 0.0f);
                r.volume = (avg - remain) * 1e-3f * texelArea * 16.0f;
                r.seed = rr_hash(pick + 3u);
                r.mark = float2(0.0f, 0.0f);
                r.theta = 0.0f;
                r.star = 0.0f;
                r.sheet = float2(0.0f, 0.0f);
                g_spawnOut.Append(r);
            }
            film *= remain / avg;
        }
    }
    g_fieldOut[id.xy] = float4(max(film, 0.0f), saturate(micro), droplets, here.w);
    g_wipeOut[id.xy] = wipe;
}

// ------------------------------------------------------------------ CSWipeStrokes: one group of 64 threads, windshield
// Before CSFieldUpdate: each arm's stroke count (a reversal of its blade starts the next stroke) and the load of the bow wave
// along each blade - the volume of the drops it carries (summed by CSUpdate's last substep into this frame's statistics),
// spread along the rubber, which the water runs along, and steadied over a few frames: the drops it is shared between
// shift along the blade from frame to frame. The rubber's lip also holds water from its last strokes, along its whole length:
// the blade's mean load over a few seconds of wiping, drying slowly while it rests.
RWByteAddressBuffer g_statsIn : register(u3);           // this frame's simulation statistics (shaders/sim.hlsl)
RWStructuredBuffer<float4> g_wipeArmsOut : register(u4); // [arm]: CountStroke, z the lip's water (uL/mm); [4 + arm * bins + bin]:
                                                         // x load (uL/mm), y this frame's
static const float kLoadSpread[4] = {0.40f, 0.24f, 0.05f, 0.01f}; // per bin of distance, summing to 1 over both sides
groupshared float gCarried[4 * kWipeLoadBins];

[numthreads(64, 1, 1)]
void CSWipeStrokes(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    uint wipers = min((uint)C.wiperC.x, 4u);
    [unroll] for (uint a = 0; a < 4u; ++a)
        gCarried[a * kWipeLoadBins + i] = (float)g_statsIn.Load(kWipeLoadOffset + (a * kWipeLoadBins + i) * 4u) * 1e-3f;
    GroupMemoryBarrierWithGroupSync();
    float keep = exp(-C.glass.z / 0.08f);
    [loop] for (uint w = 0; w < wipers; ++w) {
        float binMm = max(C.wiperA[w].z - C.wiperA[w].w, 1e-3f) * 1000.0f / (float)kWipeLoadBins;
        float sum = 0.0f;
        [unroll] for (int k = -3; k <= 3; ++k) {
            int b = (int)i + k;
            if (b >= 0 && b < (int)kWipeLoadBins) sum += gCarried[w * kWipeLoadBins + (uint)b] * kLoadSpread[abs(k)];
        }
        float now = sum / binMm;
        uint at = 4u + w * kWipeLoadBins + i;
        g_wipeArmsOut[at] = float4(lerp(now, g_wipeArmsOut[at].x, keep), now, 0.0f, 0.0f);
    }
    if (i < wipers) {
        // The blade's turn this frame, as CSFieldUpdate sweeps it.
        float4 wb = C.wiperB[i];
        float turn = wb.z > 0.5f ? wb.y - wb.x : 0.0f;
        if (wb.w > 0.5f) {
            float4 sweep = g_wiperState[4 + i];
            turn = g_wiperState[i].z * sweep.w > 0.5f ? sweep.y - sweep.x : 0.0f;
        }
        float4 arm = CountStroke(g_wipeArmsOut[i], turn);
        float carried = 0.0f;
        [loop] for (uint b = 0; b < kWipeLoadBins; ++b) carried += gCarried[i * kWipeLoadBins + b];
        float mean = carried / (max(C.wiperA[i].z - C.wiperA[i].w, 1e-3f) * 1000.0f);
        arm.z = abs(turn) >= 1e-4f ? lerp(mean, arm.z, exp(-C.glass.z / 3.0f)) : arm.z * exp(-C.glass.z / 20.0f);
        g_wipeArmsOut[i] = arm;
    }
}

// ------------------------------------------------------------------ CSDirtWipe: the windshield's wipe record for its dirt
// When a blade last passed each point, for the dust, the insects and the washer (composite.hlsl PSDirt). Its own small
// texture: the reference water keeps no record (its field and wipe record are made 8x8 while it runs), and without one no
// blade ever cleaned anything. Only the texels swept this frame are written.
[numthreads(8, 8, 1)]
void CSDirtWipe(uint3 id : SV_DispatchThreadID) {
    uint sw, sh;
    g_wipeOut.GetDimensions(sw, sh);
    if (id.x >= sw || id.y >= sh) return;
    float2 uv = (float2(id.xy) + 0.5f) / float2((float)sw, (float)sh);
    float2 p = float2((uv.x - 0.5f) * C.glass.x, (1.0f - uv.y) * C.glass.y);
    uint wipers = min((uint)C.wiperC.x, 4u);
    [loop] for (uint w = 0; w < wipers; ++w) {
        float4 wa = C.wiperA[w];
        float4 wb = C.wiperB[w];
        if (wb.w > 0.5f) {
            float4 sweep = g_wiperState[4 + w];
            wb.xyz = float3(sweep.x, sweep.y, g_wiperState[w].z * sweep.w);
        }
        if (wb.z < 0.5f) continue;
        float rad, ang;
        if (!ArmPolar(p, wa.xy, C.wiperD[w].x, C.wiperP[w], rad, ang) || rad < wa.w || rad > wa.z) continue;
        float span = wb.y - wb.x;
        float into = ang - wb.x;
        into -= 6.2831853f * floor((into + 3.14159265f) / 6.2831853f);
        if (abs(span) > 1e-5f && into * span >= 0.0f && abs(into) <= abs(span)) g_wipeOut[id.xy] = uint2(asuint(C.glass.w), kWipeValid);
    }
}
