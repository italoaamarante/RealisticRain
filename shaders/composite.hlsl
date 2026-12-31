// entries: vs:VSFullscreen=fullscreen_vs vs:VSPaneBox=pane_box_vs ps:PSComposite=composite_ps ps:PSCleanMask=clean_mask_ps ps:PSCleanPush=clean_push_ps ps:PSFogRest=fog_rest_ps ps:PSLights=lights_ps ps:PSLightsDown=lights_down_ps ps:PSLowResolve=low_resolve_ps ps:PSDirt=dirt_ps
// Draws the water on the glass over the game image:
//  pixel -> windshield point (homography) -> is the visible surface behind the glass? (depth) -> the light reaching the
//  eye is integrated over a small disc of the glass (pixel footprint + defocus of eyes focused on the road) with a few
//  taps; each tap refracts the scene through the local water surface (Snell, total internal reflection, Fresnel).
//  Raindrops at 1 m are only 1-8 px wide at 1080p, so a single sample per pixel would turn them into salt-and-pepper
//  noise; the taps read a pre-filtered height map (mip chain) matched to their spacing instead. Micro droplets and thin
//  films are far below a pixel and act statistically (scattering haze, weak prism), never as per-pixel noise.
#include "common/sim_shared.hlsli"
#include "common/arm_space.hlsli"
#include "common/random.hlsli"
#include "common/scene_depth.hlsli"
#include "common/streaks.hlsli"
#include "common/bspline.hlsli"
#include "common/sheet_surface.hlsli"
#include "common/drop_optics.hlsli"
#include "common/film_relief.hlsli"
#include "common/look_water.hlsli"
#include "common/fxw_rules.hlsli"
#include "common/fxw_wear.hlsli"
#include "common/fxw_micro.hlsli"

cbuffer CompositeCB : register(b0) { CompositeConstants K; };

// tan(FOV/2) of this frame's picture: the game's own projection of THIS frame when the composite has the cabin draw's camera
// (CameraCorrection, K.gameView.y 3 and z 1: its clip rows), else the processor's (K.proj.xy: the scan's reading judged by the
// game's raindrop draw, read back 3-4 frames late). 2026-11-17, the user's "quando dá e tira zoom muito rápido, as gotas não
// conseguem acompanhar" at any frame rate: through a zoom the processor's value is the game's of 3-4 frames before at best (38 %
// off in his log, a zoom from 22 to 35 deg); the draw's is the frame's own - no frames to wait for, at 30 fps as at 144.
static bool gTanGame = false;
static float2 gTan = float2(1.0f, 1.0f);
float2 FovTan() { return gTanGame ? gTan : K.proj.xy; }
// The side of a pixel of this pass against the picture's (1 but on the reference water's smaller picture, K.lowRes: its scale) - for
// a test made per pixel of the picture (MappingDerivatives' depth steps); K.screen stays the picture's.
float PixelScale() { return K.lowRes.x > 0.5f ? max(K.lowRes.y, 0.1f) : 1.0f; }
// The sparse samplers' grid (one pixel in `full` on each side: the window bands, the margins, the contact map, the learnt glass) in
// pixels of the picture: on the water's smaller picture the stride shrinks by its scale, so a pane keeps about as many samples (the
// window reading refuses a band under 8 - review of 2026-11-17). On the picture itself: exactly the old parity tests.
bool OnSampleGrid(float2 pos, uint full) {
    const uint s = K.lowRes.x > 0.5f ? max(1u, (uint)round((float)full * K.lowRes.y)) : full;
    return ((uint)pos.x % s) == 0u && ((uint)pos.y % s) == 0u;
}

Texture2D<float4> g_scene : register(t0);  // copy of the frame, sampled through an sRGB view (linear values), with mips
Texture2D<float> g_depth : register(t1);   // copy of the scene depth buffer (hardware values)
Texture2D<float4> g_height : register(t2); // x drop height (mm), y coverage, z radius x coverage, w depth into the body x
                                            // coverage (1 centre, 0 contact line); mips = filtered surface
Texture2D<float4> g_field : register(t3);  // x film (um), y micro-droplet coverage, z droplets left by running drops (mm)
Texture2D<float2> g_glass : register(t4);  // game glass buffer: x glass depth (projection [0,1]), y 1 / view depth (0: none)
Texture2D<float4> g_clean : register(t5);  // the scene without the cabin, with mips: what refracted rays read (PSCleanPush)
Texture2D<float4> g_lights : register(t25); // the outside's lamps at their brightness over the picture's white, half size, with
                                            // mips (PSLights): what the drops' sparks read. Unbound: no sparks
// (round 12: the lights' levels are made by the 13-tap chain - PSLightsDown -, each about 0.8 of a level wider than the 2x2 boxes the
// halos and sparks were fitted on: their reads take it back so a halo keeps its size)
static const float kLightsLodShift = 0.8f;
// In a picture of several monitor views (K.viewRef.w: 1 a view on the left, 2 one on the right, both 3): the lamps' maps of the
// views beside this one - same size, edge to edge - at t32 (left) and t33 (right). In the composite their whole maps; in
// PSLightsDown the level above the one being made, as t6 is this view's. Each view made its lamps' map from its own picture alone,
// so a lamp in one view lit no drop in the next: the drops' sparks and the fine water's halo ended in a straight line at the seam
// (the user's picture, 2026-11-17, two and three screens: "o efeito halo só aparece certo ... como se o halo só fosse renderizado
// com o objeto a vista na tela principal"). Now the levels are made reading on across the seam, and read so (LightsTap).
Texture2D<float4> g_lightsL : register(t32);
Texture2D<float4> g_lightsR : register(t33);
uint LightSeams() { return (uint)(K.viewRef.w + 0.5f); }
// The reference water (RR_COMPOSITE_LOOK 2; src/graphics/fx_water.h, shaders/fxw_water.hlsl): its surface - xy the slope
// (0.5 flat; x across the pane, y DOWN it), z the trail, w the drops' bodies, with mips -, its thick-water scalar and its blades' map.
Texture2D<float4> g_fxFinal : register(t26);
Texture2D<float2> g_fxFog : register(t27);
Texture2D<float4> g_fxWipers : register(t28);
// ... and what its worn blades left (common/fxw_wear.hlsli; fxw_water.hlsl PSFxTraces: x the film, um over a sound blade's; y its
// droplets - negative: armed -; z rivulet water; w when the rivulets were laid, s modulo kFxTracesPeriod) and the blades' strokes
// (fxw_wipers.hlsl CSFxStrokes). Unbound: a pane without worn blades.
Texture2D<float4> g_fxTraces : register(t29);
StructuredBuffer<float4> g_fxStrokes : register(t30);
// ... and its micro map (round 11; shaders/fxw_water.hlsl CSFxMicro, common/fxw_micro.hlsli FxMicroPack: the droplets too small to
// be drops - coverage, mean radius, generation - at half the water map's size). Unbound: round 10's micro droplets.
Texture2D<uint> g_fxMicro : register(t31);
RWByteAddressBuffer g_window : register(u1); // side windows: glass, opening and frame counts per band of the pane's height, then
                                             // glass and no-glass counts per cell of the pane (sim::WindowReadback)
static const uint kWindowBands = 32;         // sim::kWindowBands
static const uint kWindowMapU = 32;          // sim::kWindowMapU (cells across; kWindowBands of them up the pane)
// m: opaque surfaces this close to a door window's plane are its frame (the seal and trim around the glass: a few centimetres, with
// the modelled camera's error of up to 2 cm while driving); nearer ones are the cabin, farther ones the door or the mirror.
static const float kWindowFrameReach = 0.08f;
RWTexture2D<uint> g_contact : register(u2);  // windshield: what lies just outside the glass, in glass space (shaders/wiper.hlsl)
Texture2D<float> g_static : register(t8);     // windshield: how often each contact texel shows contact (wiper.hlsl's learning)
Texture2D<uint> g_cabinThings : register(t22); // windshield: the tracker's texel state (wiper.hlsl g_moving) - bit3 a thing of the cabin
                                              // stands in front of the glass there, bit4 none does (CabinThingAt)
Buffer<float4> g_gameConsts : register(t9);   // the game's drop-draw constants copied this frame, 64 registers per draw
Texture2D<uint2> g_wipe : register(t10);      // windshield: the wipe record, field-sized (common/streaks.hlsli, shaders/fields.hlsl)
Texture2D<float> g_outside : register(t13);   // 1 / view depth of the nearest translucent part of the vehicle that is not its glass (glass.hlsl), 0: none
StructuredBuffer<float4> g_wiperState : register(t15); // the windshield's pass: the blades tracked this frame (shaders/wiper.hlsl g_state)
Texture2D<float4> g_mainClean : register(t14); // a side view of a picture of several (K.viewRef.x): the main view's scene without the
                                              // cabin, whose top level is the light of the whole outside (FogLight)
Texture2D<float> g_fog : register(t12);       // the condensation inside the glass, 0..1 (src/simulation/cabin_fog.h): kFogCellsU x
                                              // kFogCellsV cells per pane, the panes one above the other, a pane's bottom row first
Texture2D<float4> g_sheet : register(t11);    // the flowing water sheet (shaders/sheet.hlsl): x depth (mm), yz its velocity, w turbidity
                                                // as the scene depth holds it (0: none), replayed depth-only
// m: farther glass belongs to other vehicles or buildings - 3 m, or as far as a bus's salon windows run (CompositeConstants::cabinReach;
// 2026-11-12: its passenger windows lie 2 to 10 m from the driver, and none of their glass was taken for glass)
#define kMaxCabinGlass (max(K.cabinReach.x, 3.0f))
// How far the windshield's glass at its ends may leave its plane and stay its glass: the panes' reach (paneInfo.z, 25 cm), or as far
// as it was measured to there (CompositeConstants::cabinReach.y: a coach's windshield wrapping round to its pillars).
float EndReach() { return max(K.paneInfo.z, K.cabinReach.y); }
SamplerState g_linear : register(s0);
SamplerState g_point : register(s1);
// (composite.hlsl's lamps' map seams: g_lights, g_lightsL/R and LightSeams above)
// The lamps' map at `lod`, read on into the view beside this one past its edge, as if the two were one texture (CleanTap's way: from
// this view's last texel to that view's first): the coarse levels a drop's sparks and the halos read hold a lamp a seam away too.
float3 LightsTap(float2 uv, float lod) {
    float3 own = g_lights.SampleLevel(g_linear, uv, lod).rgb;
    const uint seams = LightSeams();
    [branch] if (seams != 0u) {
        uint lw, lh, levels;
        g_lights.GetDimensions(0, lw, lh, levels);
        const float levelWidth = max((float)lw * exp2(-clamp(lod, 0.0f, (float)levels - 1.0f)), 1.0f);
        const float tx = uv.x * levelWidth; // in this level's texels
        [branch] if ((seams & 2u) != 0u && tx > levelWidth - 0.5f) {
            const float3 beside = g_lightsR.SampleLevel(g_linear, float2(0.5f / levelWidth, uv.y), lod).rgb;
            own = lerp(own, beside, saturate(tx - levelWidth + 0.5f));
        }
        [branch] if ((seams & 1u) != 0u && tx < 0.5f) {
            const float3 beside = g_lightsL.SampleLevel(g_linear, float2(1.0f - 0.5f / levelWidth, uv.y), lod).rgb;
            own = lerp(own, beside, saturate(0.5f - tx));
        }
    }
    return own;
}

struct VSOut {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

VSOut VSFullscreen(uint vid : SV_VertexID) {
    VSOut o;
    o.uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(o.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return o;
}

// One pane's pass as the rectangle of the picture its glass can lie in (four vertices, a strip), placed by the game's own camera
// of this frame: the clip rows it drew a mesh of the interior model with (c4, c5 and c7 of that draw's constants, beside the
// rows CameraCorrection reads; x, y and the depth of a point of the model). The box the glass may lie in (K.boxCentre, boxU,
// boxV, boxN: the pane's rectangle with its margins, as deep as glass leaves its plane) is carried to the picture corner by
// corner; its edges that cross the plane 5 cm in front of the eye are cut there. A scissor laid on the processor by the
// modelled camera lay where the pane had been two or three frames before: in the first frames of a quick turn of the head the
// pane's glass was outside it, and had no water (session gp02, a door window for two frames).
VSOut VSPaneBox(uint vid : SV_VertexID) {
    uint cb = (uint)K.gameView.x;
    float4 rx = g_gameConsts[cb + 4], ry = g_gameConsts[cb + 5], rw = g_gameConsts[cb + 7];
    // (no depth row of a camera: the copy is not this frame's - the whole picture then, as the correction is off for it)
    bool whole = abs(dot(rw.xyz, rw.xyz) - 1.0f) > 0.01f;
    static const float kNear = 0.05f; // m in front of the eye
    float3 clip[8]; // x, y, depth
    for (uint c = 0; c < 8; ++c) {
        float3 s = float3((c & 1u) != 0u ? 1.0f : -1.0f, (c & 2u) != 0u ? 1.0f : -1.0f, (c & 4u) != 0u ? 1.0f : -1.0f);
        float4 p = float4(K.boxCentre.xyz + K.boxU.xyz * s.x + K.boxV.xyz * s.y + K.boxN.xyz * s.z, 1.0f);
        clip[c] = float3(dot(rx, p), dot(ry, p), dot(rw, p));
    }
    float2 lo = float2(1e9f, 1e9f), hi = float2(-1e9f, -1e9f);
    for (uint a = 0; a < 8; ++a) {
        if (clip[a].z >= kNear) {
            float2 n = clip[a].xy / clip[a].z;
            lo = min(lo, n);
            hi = max(hi, n);
        }
        // The box's edges from this corner (to the corners one bit apart, each edge once): cut at the near plane.
        for (uint bit = 0; bit < 3; ++bit) {
            uint b = a ^ (1u << bit);
            if (b < a || (clip[a].z >= kNear) == (clip[b].z >= kNear)) continue;
            float t = (kNear - clip[a].z) / (clip[b].z - clip[a].z);
            float2 n = lerp(clip[a].xy, clip[b].xy, t) / kNear;
            lo = min(lo, n);
            hi = max(hi, n);
        }
    }
    if (whole) {
        lo = float2(-1.0f, -1.0f);
        hi = float2(1.0f, 1.0f);
    }
    lo = clamp(lo - K.boxN.w, -1.0f, 1.0f);
    hi = clamp(hi + K.boxN.w, -1.0f, 1.0f);
    if (any(hi <= lo)) lo = hi = float2(-2.0f, -2.0f); // nothing of the box in the picture: no pixel
    float2 ndc = float2((vid & 1u) != 0u ? hi.x : lo.x, (vid & 2u) != 0u ? hi.y : lo.y);
    VSOut o;
    o.pos = float4(ndc, 0.0f, 1.0f);
    o.uv = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
    return o;
}

float LinearDepth(float d) {
    float n = K.depth.x, f = K.depth.y;
    if (K.depth.z > 0.5f) return f > 0.0f ? f * n / (d * (f - n) + n) : n / max(d, 1e-7f);
    return f * n / max(f - d * (f - n), 1e-7f);
}

// Metric view depth of a value of the scene depth buffer. The cabin and the world are drawn with their own reversed,
// infinite projections (projection depth = near / view depth) into separate ranges of the viewport depth.
float SceneViewDepth(float d) { return SceneViewDepth(d, K.depth.x, K.depth2); }

// A door window going down or up (2026-11-12, the user: "fazer a condensação e a chuva seguirem o vidro quando abaixa, pq eles ainda
// ficam com um atraso"): its glass's top as read on the GPU from the frame before (shaders/window_top.hlsl) - not three frames late
// and after a run of readings confirmed it, as the follower that moves the water in the simulation has it. Where the two differ by more
// than kWindowNowDeadband the water and the condensation are drawn that much farther down (or up) the glass, and cut at that top: they
// stay with the glass from its first moving frame. Still, the follower sits on the level and nothing moves.
StructuredBuffer<float4> g_windowNow : register(t16);
static const float kWindowNowDeadband = 0.003f; // m: a reading's grain
static float gWinDraw = 0.0f;                    // m: the water drawn this much farther down the glass than the simulation has it
static float gFogDraw = 0.0f;                    // m: the condensation's cells, the same
static float gWinTop = 1000.0f, gFogTop = 1000.0f; // m above the pane's bottom: where the lowered glass's water and veil are cut
void ReadWindowNow() {
    gWinTop = K.window.w;
    gFogTop = K.fog.w;
    if (K.windowNow.y < 0.5f) return;
    float4 now = g_windowNow[0];
    if (now.y < 0.5f) return;
    // Closed (the glass meets the frame, or runs up to the pane's top): at the closed top the follower learnt, which the water and the
    // veil were laid by - not the bands' coarser reading of it, which would move them on a closed window.
    float closed = K.windowNow.z;
    float top = abs(now.z - 2.0f) < 0.5f ? closed : min(now.x, closed);
    float cut = top < closed - kWindowNowDeadband ? top : 1000.0f;
    if (abs(top - K.windowNow.x) > kWindowNowDeadband) {
        gWinDraw = clamp(K.windowNow.x - top, -0.3f, 0.3f);
        gWinTop = cut;
    }
    if (abs(top - K.windowNow.w) > kWindowNowDeadband) {
        gFogDraw = clamp(K.windowNow.w - top, -0.3f, 0.3f);
        gFogTop = cut;
    }
}

float2 GlassToTex(float2 g) { return float2(g.x / K.glass.x + 0.5f, 1.0f - (g.y + gWinDraw) / K.glass.y); }
// The film field and the water sheet of a door window whose glass moves: their content moves by whole rows of their grids, and the
// rest of the move (K.window.x, .y: m down the glass) is drawn by reading them that much higher - the water rides with the glass
// smoothly, an exact copy in memory (no blur). The height map's drops move exactly: GlassToTex.
float2 FieldTex(float2 g) { return GlassToTex(g + float2(0.0f, K.window.x)); }
float2 SheetTex(float2 g) { return GlassToTex(g + float2(0.0f, K.window.y)); }

float Luma(float3 c) { return dot(c, float3(0.2126f, 0.7152f, 0.0722f)); }

float3 LinearToSrgb(float3 c) { return c <= 0.0031308f ? 12.92f * c : 1.055f * pow(c, 1.0f / 2.4f) - 0.055f; }

// Interleaved gradient noise (Jimenez 2014): a stable per-pixel rotation of the tap pattern.
float Ign(float2 px) { return frac(52.9829189f * frac(dot(px, float2(0.06711056f, 0.00583715f)))); }

struct Surface {
    float h;      // drop height (mm)
    float2 grad;  // surface gradient along glass x/y (dimensionless)
    float cover;  // fraction of the tap area covered by drops
    float radius; // coverage-weighted contact radius of those drops (mm)
    float core;   // coverage-weighted depth into the water body: 1 at the centre, 0 at the contact line
    float curv;   // curvature of the surface (1/m): the larger of its curvatures along glass x and y
    float edge;   // the water sheet's distance to its contact line where the sample sits, as the resolve coded it (common/sheet_surface.hlsli
                  // SheetLineCode; the core of the sample's own texel, not the five taps' blend, which leans into the sheet by a third of a
                  // texel at its line)
    float2 edgeDir; // which way that distance grows along the glass (glass frame, not unit: the code's change across the taps): the
                    // contact line's normal into the sheet, along which its bands are measured on screen (the review's R4S-6)
    float rough;  // the water sheet's sub-texel slope spread (common/sheet_surface.hlsli SheetRoughOf, from the radius channel; 0 for a drop)
};

// Cubic B-spline sampling by four bilinear taps (CubicTaps): common/bspline.hlsli.

// Drop surface around glass point g, filtered to `lod`; gradient by central differences at the texel scale of that lod. The
// outline is read over the same five taps: from one, anything a texel or two across has the texel grid's square outline. The
// slope stays on the wider differences: taken across a texel it shows every texel as a facet in the refracted scene.
// The curvature is the larger of the two along the glass's axes: half the Laplacian, as before, was a spherical cap's curvature but half
// that of a wave along its crests' normal, so the refracted scene was read almost unfiltered where the sheet's waves fold it (the
// review's R3S-1).
Surface SampleSurface(float2 g, float lod, float stepM) {
    float2 t = GlassToTex(g);
    float2 du = float2(stepM / K.glass.x, 0.0f);
    float2 dv = float2(0.0f, stepM / K.glass.y);
    float4 c = g_height.SampleLevel(g_linear, t, lod);
    float4 x1 = g_height.SampleLevel(g_linear, t + du, lod);
    float4 x0 = g_height.SampleLevel(g_linear, t - du, lod);
    float4 y1 = g_height.SampleLevel(g_linear, t - dv, lod); // +y on the glass is -v in the texture
    float4 y0 = g_height.SampleLevel(g_linear, t + dv, lod);
    float4 v = 0.5f * c + 0.125f * (x1 + x0 + y1 + y0);
    Surface s;
    s.h = v.x;
    s.cover = saturate(v.y);
    s.radius = v.z / max(v.y, 1e-3f);
    s.core = v.w / max(v.y, 1e-3f);
    s.grad = float2(x1.x - x0.x, y1.x - y0.x) / (2.0f * stepM * 1000.0f);
    s.curv = max(abs(x1.x + x0.x - 2.0f * c.x), abs(y1.x + y0.x - 2.0f * c.x)) * 1e-3f / (stepM * stepM);
    s.edge = c.w / max(c.y, 1e-3f);
    s.edgeDir = float2(x1.w / max(x1.y, 1e-3f) - x0.w / max(x0.y, 1e-3f), y1.w / max(y1.y, 1e-3f) - y0.w / max(y0.y, 1e-3f));
    s.rough = SheetRoughOf(s.radius);
    return s;
}

// The water sheet's own depth (mm) behind its contact line: the larger of its depth 1.5 and 3.5 mm in from the line (bilinear: a cell is
// 4.5 mm), along the line's normal nG (glass frame, unit, into the sheet) from glass point tapG, which lies lineMm into the sheet.
float SheetFilmBehind(float2 tapG, float2 nG, float lineMm) {
    float2 a = tapG + nG * (1e-3f * (1.5f - lineMm)), b = tapG + nG * (1e-3f * (3.5f - lineMm));
    return max(max(g_sheet.SampleLevel(g_linear, SheetTex(a), 0).x, g_sheet.SampleLevel(g_linear, SheetTex(b), 0).x), 0.0f);
}

// A coarse mip of the refraction source read smooth: wide blurs do not crawl with the mip's texel grid when the head moves.
// `level` is a whole mip level.
// In a picture of several monitor views the scene goes on in the view beside this one (K.viewRef.y a view on the left, z on the
// right: t23, t24 - the same size, edge to edge). A coarse level read near this view's edge is read on across the seam as if the
// two were one texture: between this view's last texel and that view's first, then in that view. Read from this view alone, the
// wide blurs - the condensation's light, the scene gone soft behind it - ended at each view's edge with that view's own average,
// and the veil showed a step at every seam (session e319).
Texture2D<float4> g_seamL : register(t23);
Texture2D<float4> g_seamR : register(t24);
float3 CleanTap(float2 uv, float level, float levelWidth) {
    float3 own = g_clean.SampleLevel(g_linear, uv, level).rgb;
    float tx = uv.x * levelWidth; // in this level's texels
    [branch] if (K.viewRef.z > 0.5f && tx > levelWidth - 0.5f) {
        float3 beside = g_seamR.SampleLevel(g_linear, float2(max(tx - levelWidth, 0.5f) / levelWidth, uv.y), level).rgb;
        own = lerp(own, beside, saturate(tx - levelWidth + 0.5f));
    }
    [branch] if (K.viewRef.y > 0.5f && tx < 0.5f) {
        float3 beside = g_seamL.SampleLevel(g_linear, float2(1.0f + min(tx, -0.5f) / levelWidth, uv.y), level).rgb;
        own = lerp(own, beside, saturate(0.5f - tx));
    }
    return own;
}

float3 SampleSceneSmooth(float2 uv, float level) {
    uint w, h, levels;
    g_clean.GetDimensions(0, w, h, levels);
    uint l = (uint)level;
    float lw = (float)max(w >> l, 1u);
    Cubic q = CubicTaps(uv, float2(lw, max(h >> l, 1u)));
    return q.g0.y * (q.g0.x * CleanTap(float2(q.p0.x, q.p0.y), level, lw) + q.g1.x * CleanTap(float2(q.p1.x, q.p0.y), level, lw)) +
           q.g1.y * (q.g0.x * CleanTap(float2(q.p0.x, q.p1.y), level, lw) + q.g1.x * CleanTap(float2(q.p1.x, q.p1.y), level, lw));
}

// ---- condensation on the inside of the glass (src/simulation/cabin_fog.h; K.fog). How much lies at glass point g of this pane,
// 0..1: the pane's cells read as a cubic B-spline (they are centimetres wide: bilinear shows them as diamonds), the taps kept on the
// pane's own rows of the texture. FogCellsAt: of the pane at place `pane` of the texture, at fractions f of that pane (across from
// its left edge, up from its bottom; beyond the pane, its edge's).
float FogCellsAt(float2 f, float pane) {
    float2 size = float2((float)kFogCellsU, (float)(kFogCellsV * kFogPaneRows));
    float row0 = pane * (float)kFogCellsV;
    float2 uv = float2(saturate(f.x), (row0 + saturate(f.y) * (float)kFogCellsV) / size.y);
    Cubic q = CubicTaps(uv, size);
    float2 py = clamp(float2(q.p0.y, q.p1.y), (row0 + 0.5f) / size.y, (row0 + (float)kFogCellsV - 0.5f) / size.y);
    return q.g0.y * (q.g0.x * g_fog.SampleLevel(g_linear, float2(q.p0.x, py.x), 0) + q.g1.x * g_fog.SampleLevel(g_linear, float2(q.p1.x, py.x), 0)) +
           q.g1.y * (q.g0.x * g_fog.SampleLevel(g_linear, float2(q.p0.x, py.y), 0) + q.g1.x * g_fog.SampleLevel(g_linear, float2(q.p1.x, py.y), 0));
}


// Pane point g as a point of the pane's own glass: the same while the glass is closed, the drop higher on a lowered one. The veil's
// clouds, its thicker rim and its grain (FogVeil, FogLight) are the glass's: read at the pane's point they stood still in the door
// while the glass went down and up through them.
float2 FogGlassPoint(float2 g) { return float2(g.x, g.y + K.fog.z * K.glass.y); }

// A smooth pattern 0..1, `p` in cells. Gradient noise with a quintic fade: the value noise it replaces (a random value at each
// corner of a square grid) shows its grid - the veil's clouds and their thin places came in blocks with straight edges, the scene
// behind showing through them as dark squares: "essa falha de baixa resolução" (the user's print, 2026-11-16).
float2 FogGradient(int2 c) {
    float a = rr_unorm(rr_hash2((uint)c.x, (uint)c.y)) * 6.2831853f;
    return float2(cos(a), sin(a));
}
float FogNoise(float2 p) {
    float2 c = floor(p), f = p - c;
    float2 u = f * f * f * (f * (f * 6.0f - 15.0f) + 10.0f);
    int2 n = int2(c);
    float a = dot(FogGradient(n), f), b = dot(FogGradient(n + int2(1, 0)), f - float2(1.0f, 0.0f));
    float d = dot(FogGradient(n + int2(0, 1)), f - float2(0.0f, 1.0f)), e = dot(FogGradient(n + int2(1, 1)), f - float2(1.0f, 1.0f));
    return saturate(0.5f + 0.75f * lerp(lerp(a, b, u.x), lerp(d, e, u.x), u.y));
}

// The cells are the glass's own (row 0 its bottom edge): a lowered glass's point at pane height y is the glass's y + its drop.
// Read at a point moved by a smooth pattern of about a cell (the glass's own: it rides with a lowered glass). The cells are
// centimetres wide, and read in place a clearing front ran along their rows and columns, in blocks: "zonas de pixels grandes"
// (the user, 2026-11-16); moved, the front runs in lobes, as a front of condensation does.
float FogCells(float2 g) {
    float2 cellM = K.glass.xy / float2((float)kFogCellsU, (float)kFogCellsV);
    float2 q = FogGlassPoint(g);
    float2 warp = float2(FogNoise(q / (3.0f * cellM) + 13.0f), FogNoise(q / (3.0f * cellM) + 71.0f)) - 0.5f;
    warp += 0.5f * (float2(FogNoise(q / cellM + 5.0f), FogNoise(q / cellM + 37.0f)) - 0.5f);
    float2 gw = g + warp * (1.4f * cellM);
    return FogCellsAt(float2(gw.x / K.glass.x + 0.5f, (gw.y + gFogDraw) / K.glass.y + K.fog.z), K.fog.y);
}

// How much of the view the condensation takes there, 0..1, at glass point g of a pane of `size` (m). It is a layer of droplets tens
// of micrometres across, far under a pixel: a veil that scatters the light, not drops. How thick the veil lies is the cells' amount
// times what the glass makes of it there, and that is anything but even (the first version was one flat sheet, and far too strong:
// "muito forte, muito uniforme", the user, 2026-11-09): it lies in clouds - patches a forearm, a hand and a finger across, where the
// glass is less clean or colder, down to under a third of the thickest - and thicker toward the glass's rim, where the glass is coldest
// and the cabin's air stands still. Through the thick of it the outside's shapes are lost; through the thin clouds the road still
// shows, dulled. A little of it lays no veil at all, so a clearing front stays a front.
float FogVeil(float2 g, float cells, float2 size) {
    // (each octave turned its own way, so that no axis of the glass shows in them)
    float2 g1 = float2(0.8f * g.x - 0.6f * g.y, 0.6f * g.x + 0.8f * g.y), g2 = float2(0.28f * g.x + 0.96f * g.y, -0.96f * g.x + 0.28f * g.y);
    float cloud = 0.5f * FogNoise(g / 0.30f + 5.0f) + 0.3f * FogNoise(g1 / 0.11f + 31.0f) + 0.2f * FogNoise(g2 / 0.05f + 17.0f);
    float edge = max(min(min(g.x + 0.5f * size.x, 0.5f * size.x - g.x), min(g.y, size.y - g.y)), 0.0f);
    // (2026-11-17, the user: "aquela condensação branca que vai se formando depois, tem como deixar mais uniforme? Sem tantas zonas com
    // diferença de intensidade" - the clouds were a third to all of the thickest (0.35-1.2, sharpened by a smoothstep) and the rim up to
    // 1.9 times the middle: now a gentle play, 0.65-0.9 with the same mean, no sharpening, the rim up to 1.5 times)
    float thick = cells * (0.65f + 0.25f * cloud) * (0.8f + 0.4f * exp(-edge / 0.16f)) * K.fog.x;
    return (1.0f - exp(-3.0f * max(thick - 0.03f, 0.0f))) * 0.9f;
}

// What a fogged point of the glass sends to the eye in place of the view. The droplets scatter the light that comes through the
// glass over a wide angle: nothing of the outside keeps its shape, only where it is bright and where dark (the scene's coarsest
// levels, with a share of all the outside's light - it comes from every side), washed toward grey. On top the veil's own light:
// the daylight the droplets send back into the cabin, which makes fogged glass milky by day and next to black at night. A faint
// grain a few millimetres across stays on the glass when the head moves: the eye reads the veil as lying on the glass.
float3 FogLight(float2 uv, float2 g) {
    uint w, h, levels;
    g_clean.GetDimensions(0, w, h, levels);
    float top = (float)levels - 1.0f;
    float3 outside = g_clean.SampleLevel(g_linear, float2(0.5f, 0.5f), top).rgb; // all of the outside's light
    // ... over the last seconds (K.fogAmbient), not this frame's picture: its average swung with where the camera looked - up at the
    // sky the whole veil turned milky, down at the road it thinned - "a condensação mudando de intensidade conforme o ângulo da câmera"
    // (the user, 2026-11-13). This frame's only until the smoothed light is known.
    if (K.fogAmbient.w > 0.5f) outside = K.fogAmbient.rgb;
    else [branch] if (K.viewRef.x > 0.5f) { // (a side view: the main view's, one tone of the veil across the views)
        uint mw, mh, mLevels;
        g_mainClean.GetDimensions(0, mw, mh, mLevels);
        outside = g_mainClean.SampleLevel(g_linear, float2(0.5f, 0.5f), (float)mLevels - 1.0f).rgb;
    }
    // (the scene two levels coarser than before - a handful of texels across the whole picture, read as a spline: where the
    // outside is bright and where dark, with no outline left. At level 6 a bright sky between trees stood in the veil as a pale
    // block with corners, "uma parte branca ... efeito de baixa resolução": the user, 2026-11-16)
    float3 wide = lerp(SampleSceneSmooth(uv, min(8.0f, max(top - 1.0f, 0.0f))), outside, 0.35f);
    float3 veil = lerp(wide, Luma(wide) * float3(1.0f, 1.0f, 1.0f), 0.3f) + 0.16f * Luma(outside);
    return veil * (0.975f + 0.05f * FogNoise(g / 0.0025f + 3.0f));
}

// What still comes straight through the veil is no longer sharp, by how far behind the glass it lies. Droplets tens of micrometres
// across turn most of the light they scatter by a degree or so: a point far beyond the glass spreads into a soft patch before it
// fades into the veil's even light, while what lies ON the glass - the water on its outside, a blade - keeps its outline (the
// patch is the angle times the distance behind the scattering layer: frosted glass shows a hand laid on it and blurs the room).
// Until 2026-11-14 the picture under the veil was the sharp one at a lower contrast, and the most contrasted thing in view read as
// seen through no condensation at all: the reflecting glass of an outside mirror, a bright sky and black trees half a metre
// behind the door window - "o vidro do espelho continua limpo" (session 142t; the user's picture of 2026-11-14). Measured there:
// the veil lay on the mirrors as on the scenery beside them (46-49 % of their contrast and 24 % of their fine detail kept, against
// 60 % and 20 %) - nothing was left out, the outlines just stayed.
// `sharp`: the scene at this pixel; glassZ: the glass's view depth there; vis: the veil's share. The soft share is the scene
// without the cabin (g_clean), so a window's frame does not bleed into it. `override perfmask 65536`: the sharp picture, as before.
static const float kFogSoftFull = 0.55f; // the veil from which all the light that comes through has been turned at least once
static const float kFogSoftPx = 26.0f;   // px of a 1080-line picture: the patch of a point far beyond the glass then (about 1.2 deg)
// The patch's radius (px) for what the pixel at depth-texture point duv shows behind glass at view depth glassZ, under a veil `vis`.
float FogSoftRadius(float2 duv, float glassZ, float vis) {
    if ((((uint)(K.perf.x + 0.5f)) & 65536u) != 0u || K.depth.w < 0.5f) return 0.0f; // (PerfOff is declared further down)
    float sceneZ = SceneViewDepth(g_depth.SampleLevel(g_point, duv, 0));
    float beyond = saturate(1.0f - glassZ / max(sceneZ, glassZ + 1e-3f)); // 0 on the glass, 1 far beyond it
    return saturate(vis / kFogSoftFull) * kFogSoftPx * beyond * K.screen.y / 1080.0f;
}
// The water on the glass's outside is seen through the same veil, and what IT shows is the outside too. A thin line of water a worn
// blade leaves, a film, a flat sheet, a droplet's clear middle are weak lenses: the world through them stands as far behind the glass
// as it does beside them and goes as soft; only a bead's strong lens draws its own small picture right at the glass, and that one
// is already softer than the veil makes anything (WaterColor's level by the lens's magnification). So every read of the outside the
// water makes is taken no sharper than the veil leaves the scene at this pixel: the level of FogSoftRadius, set by PSComposite
// before the water is drawn (0: no veil, as before).
// (Session e314 laid the water's difference from the sharp scene on the softened one - dark drops went black; session e315 showed
// the water's own pixel wherever it differed from the scene - and through every streak and every small standing drop the outside
// stood sharp in the middle of the veil: "os riscos ... acabam deixando a visibilidade do lado de fora completamente limpa, como
// se os riscos ignorassem a condensação, o mesmo vale para as gotas ... mais pequenas, é possível ver o lado de fora nitidamente
// através delas", the user watching it.)
static float gFogLod = 0.0f;
// The scene without the cabin at a level of its mips, read smooth from the second level on (two whole levels, blended:
// SampleSceneSmooth lays its taps on one level's texels - read at a level between two, a wide blur crawls with the grid as the
// head moves; found by review, 2026-11-14).
float3 SceneAtLevel(float2 uv, float level) {
    uint w, h, levels;
    g_clean.GetDimensions(0, w, h, levels);
    float top = (float)levels - 1.0f;
    level = clamp(level, 0.0f, top);
    float3 c;
    [branch] if (level < 2.0f) {
        c = g_clean.SampleLevel(g_linear, uv, level).rgb;
    } else {
        float below = floor(level);
        c = lerp(SampleSceneSmooth(uv, below), SampleSceneSmooth(uv, min(below + 1.0f, top)), level - below);
    }
    return c;
}
// `radius`: FogSoftRadius of the pixel.
float3 FogSoft(float2 uv, float3 sharp, float radius) {
    if (radius <= 1.0f) return sharp;
    uint w, h, levels;
    g_clean.GetDimensions(0, w, h, levels);
    float top = (float)levels - 1.0f;
    float level = min(log2(radius), top);
    float below = floor(level);
    float3 soft = lerp(SampleSceneSmooth(uv, below), SampleSceneSmooth(uv, min(below + 1.0f, top)), level - below);
    return lerp(sharp, soft, saturate(radius - 1.0f));
}
float3 FogThrough(float2 uv, float2 duv, float3 sharp, float glassZ, float vis) { return FogSoft(uv, sharp, FogSoftRadius(duv, glassZ, vis)); }

// ---- the droplets a running drop leaves behind. At 0.2-0.8 mm across they are far smaller than the height map's texels, so
// each pixel works them out. The field tells each cell of the glass what the last drop to cross it left: the size its water
// allows (z) and that drop's seed (w). Places and sizes come from that seed: another drop, other droplets. Read at the cell's
// centre, so that all the pixels around a droplet agree on it. In patches a few cells wide, as defects and the film's
// breakup leave them: an even scatter reads as a printed pattern.
static const float kDropletCell = 0.0018f; // m
static const float kDropletSites = 0.45f;  // share of the cells that hold one on average: 0.14 per mm2, one every 2.4 mm of a 3 mm wide track

struct Droplet {
    float cover; // share of the pixel's blur disc it fills
    Surface s;   // its surface here
};

// The largest droplet over glass point g, seen through a blur disc of `blur` (m).
Droplet LeftDroplet(float2 g, float blur, float2 fieldSize) {
    Droplet best;
    best.cover = 0.0f;
    best.s = (Surface)0;
    // The cells lie on the water, not on the glass: a door window's water moves with its glass (K.window.z, its whole move down the
    // glass), and laid on the glass the droplets were dealt anew each time the field moved under them.
    float2 gw = g + float2(0.0f, K.window.z + gWinDraw);
    int2 base = int2(floor(gw / kDropletCell));
    float sinT = sin(K.style.w);
    [loop] for (int y = -1; y <= 1; ++y) {
        [loop] for (int x = -1; x <= 1; ++x) {
            int2 c = base + int2(x, y);
            float2 texel = saturate(FieldTex((float2(c) + 0.5f) * kDropletCell - float2(0.0f, K.window.z))) * fieldSize;
            float4 left = g_field.Load(int3(min(int2(texel), int2(fieldSize) - 1), 0));
            uint seed = rr_hash3((uint)c.x, (uint)c.y, (uint)left.w);
            float patchShare = 2.0f * rr_unorm(rr_hash3((uint)(c.x >> 2), (uint)(c.y >> 2), (uint)left.w + 7u));
            if (left.z > 0.02f && rr_unorm(seed) <= kDropletSites * patchShare) {
                uint s1 = rr_hash(seed), s2 = rr_hash(s1), s3 = rr_hash(s2), s4 = rr_hash(s3);
                float2 centre = (float2(c) + float2(rr_unorm(s1), rr_unorm(s2))) * kDropletCell;
                float size = rr_unorm(s3);
                float rMm = (left.z - 0.12f * rr_unorm(s4)) * (0.45f + 1.1f * size * size);
                float r = max(rMm, 1e-6f) * 1e-3f;
                float2 to = gw - centre;
                float dist = length(to);
                float cover = (1.0f - smoothstep(max(r - blur, 0.0f), r + blur, dist)) * min(r * r / (blur * blur), 1.0f);
                if (rMm > 0.0f && cover > best.cover) {
                    best.cover = cover;
                    // A spherical cap of contact radius r, read at this point.
                    float capR = r / sinT, rho = min(dist, r);
                    best.s.grad = -to / max(dist, 1e-7f) * rho * rsqrt(max(capR * capR - rho * rho, 1e-12f));
                    best.s.cover = 1.0f;
                    best.s.radius = rMm;
                    best.s.core = 1.0f - rho / r;
                }
            }
        }
    }
    return best;
}

// ---- what the wiper blades leave (the design notes). Each defect in a blade's rubber leaves a line of water along
// the arc it sweeps, a few tenths of a millimetre wide: under a pixel at 1080p, so it is drawn by the share of the pixel's blur
// disc it covers, never decided per pixel (that flickers as the head moves). A line is a little cylindrical lens: it smears the
// scene across itself, toward the pivot and away. Within a second or so it breaks up into a lace of droplets along the arc, the
// thin lines first, which stays until it dries, the film drowns it or a running drop takes it up; the next pass lays the lines
// anew, a nick's at the same radius. The record tells each texel of the glass which blade last wiped it, going which way, when,
// and how wet its rubber was there; the defects come from the blade's seed (common/streaks.hlsli).
static const float kLineCrestUm = 8.0f;  // a full line's crest: its edges slope by 4 x crest / width
static const float kLaceStretch = 0.02f; // m of arc that breaks up at one time

// Smooth noise along an arc (0..1, period about 1 at x): a line's water is never even along it - it thins, swells and breaks off
// where the rubber met more or less water on that pass.
float ArcNoise(float x, uint salt) {
    float i = floor(x);
    float f = x - i;
    f = f * f * (3.0f - 2.0f * f);
    uint k = (uint)((int)i + 1048576);
    return lerp(rr_unorm(rr_hash2(k, salt)), rr_unorm(rr_hash2(k + 1u, salt)), f);
}

struct Streaks {
    float lines;   // share of the blur disc the lines cover
    float2 across; // glass direction across the line that covers most (from the pivot)
    float slope;   // that line's slope at its edges
    Droplet lace;  // the lace droplet that covers most
    float age;     // s since the pass (1e9: no pass recorded, or a drop has run over it)
    float water;   // how wet the rubber's edge was on that pass
    float smear;   // share of the blur disc a worn edge's smear covers (ridges of film along the arc, below a pixel)
    float smearSlope; // their slope
    float2 smearAcross; // glass direction across them (from the pivot)
};

// Seconds since a blade last wiped glass point g (the windshield's wipe record; 1e9 where no pass is recorded, off the
// record, or on a pane without one).
float SinceWipe(float2 g, float2 fieldSize) {
    float2 t = GlassToTex(g);
    if (K.wipe.w < 0.5f || any(t < 0.0f) || any(t >= 1.0f)) return 1e9f;
    uint2 rec = g_wipe.Load(int3(min(int2(t * fieldSize), int2(fieldSize) - 1), 0));
    if ((rec.y & kWipeValid) == 0u) return 1e9f;
    return max(K.proj.w - asfloat(rec.x), 0.0f);
}

Streaks WiperStreaks(float2 g, float blur, float2 fieldSize) {
    Streaks o = (Streaks)0;
    o.lines = 0.0f;
    o.across = float2(0.0f, 0.0f);
    o.slope = 0.0f;
    o.lace.cover = 0.0f;
    o.lace.s = (Surface)0;
    o.age = 1e9f;
    o.water = 0.0f;
    o.smear = 0.0f;
    o.smearSlope = 0.0f;
    o.smearAcross = float2(0.0f, 0.0f);
    float2 t = GlassToTex(g);
    // One exit (fxc takes the early returns for an uninitialised result): 2 is the record without the lines.
    bool recorded = K.wipe.w >= 0.5f && K.wipe.w <= 1.5f && all(t >= 0.0f) && all(t < 1.0f);
    uint2 rec = recorded ? g_wipe.Load(int3(min(int2(t * fieldSize), int2(fieldSize) - 1), 0)) : uint2(0u, 0u);
    if (recorded && (rec.y & kWipeValid) != 0u && (rec.y & kWipeCrossed) == 0u) {
        uint arm = WipeArm(rec.y), stroke = WipeStroke(rec.y), dir = WipeDir(rec.y);
        float age = max(K.proj.w - asfloat(rec.x), 0.0f);
        float water = WipeWater(rec.y);
        o.age = age;
        o.water = water;
        float4 wa = K.wipeArm[arm];
        float4 wp = K.wipePanto[arm];
        float2 rel = g - wa.xy;
        float r = max(length(rel), 1e-4f);
        float s = sqrt(max(r * r - wa.z * wa.z, 0.0f)); // where along the blade's line this radius lies
        // The angle around the pivot from the park position: no stroke runs across the seam opposite it.
        float2 park = float2(cos(wa.w), sin(wa.w));
        float ang = atan2(park.x * rel.y - park.y * rel.x, dot(park, rel));
        float2 radial = rel / r, along = float2(-radial.y, radial.x);
        // A pantograph's blade keeps its direction (common/arm_space.hlsli): a point of its rubber runs on the arc its middle runs on,
        // moved along the blade - a defect's line lies at one radius of the arm's space, along the arc of radius R (wp.x).
        float arcR = -1.0f;
        if (wp.x > 0.0f) {
            float ra, aa;
            if (!ArmPolar(g, wa.xy, 0.0f, wp, ra, aa)) ra = 1e3f;
            r = ra;
            s = ra;
            float da = aa - wa.w;
            ang = da - 6.2831853f * floor((da + 3.14159265f) / 6.2831853f);
            radial = float2(cos(aa), sin(aa));
            along = float2(-radial.y, radial.x);
            arcR = wp.x;
        }
        float sinT = sin(K.style.w);
        uint truck = asuint(K.wipe.y);
        int cell = (int)floor(s / kStreakCell);
        float covered = 0.0f;
        [unroll] for (int k = -1; k <= 1; ++k) {
            BladeDefect d = StreakDefectAt(arm, cell + k, stroke, dir, K.wipe.x, truck);
            float strength = StreakStrength(d, water);
            if (strength <= 0.0f) continue;
            float rd = sqrt(d.s * d.s + wa.z * wa.z); // the radius its line runs at
            float x = r - rd;
            float arc = ang * (arcR > 0.0f ? arcR : rd);
            uint site = (uint)(cell + k + 4096);
            uint passSalt = site * 1024u + stroke * 8u + dir * 4u + arm;
            float even = 0.65f * ArcNoise(arc / 0.015f, passSalt) + 0.35f * ArcNoise(arc / 0.004f, passSalt + 0x5bd1e995u);
            strength *= smoothstep(0.2f, 0.6f, even);
            if (strength <= 0.0f) continue;
            float w = d.width * (0.6f + 0.4f * water) * (0.5f + 0.8f * even);
            float crest = kLineCrestUm * strength;
            // It breaks up after 0.3 to 1.5 s, the thinnest first, each stretch of arc at its own time; it dries at the film's
            // rate, the lace's droplets (thicker) three times as slowly.
            uint stretch = rr_hash3(site, (uint)((int)floor(arc / kLaceStretch) + 65536), stroke * 8u + dir * 4u + arm);
            float breakAt = lerp(0.3f, 1.5f, saturate((w - 1e-4f) / 6e-4f)) * (0.6f + 0.8f * rr_unorm(stretch));
            float broken = smoothstep(breakAt, breakAt + 0.2f, age);
            float lineLeft = saturate(1.0f - age * K.wipe.z / crest);
            float laceLeft = saturate(1.0f - age * K.wipe.z / (3.0f * crest));
            // The line: the share of the blur disc's width it covers.
            float cover = saturate((min(x + 0.5f * w, blur) - max(x - 0.5f * w, -blur)) / (2.0f * blur)) * strength * (1.0f - broken) * lineLeft;
            if (cover > covered) {
                covered = cover;
                o.across = radial;
                o.slope = 4.0f * crest * 1e-6f / w;
            }
            o.lines = 1.0f - (1.0f - o.lines) * (1.0f - cover);
            // The lace: the line's water gathered into droplets about 4.5 widths apart along the arc, some missing, each a little off
            // the line - an even row reads as printed.
            if (broken <= 0.0f || laceLeft <= 0.0f || abs(x) > 2.0f * w + blur) continue;
            float spacing = 4.5f * w;
            int j0 = (int)floor(arc / spacing);
            [unroll] for (int j = -1; j <= 1; ++j) {
                uint q = rr_hash3((uint)(j0 + j + 1048576), site, stroke * 8u + dir * 4u + arm);
                if (rr_unorm(q) > 0.8f) continue;
                uint q1 = rr_hash(q), q2 = rr_hash(q1), q3 = rr_hash(q2);
                float2 to = float2(r - (rd + (rr_unorm(q2) - 0.5f) * 0.6f * w), arc - ((float)(j0 + j) + 0.2f + 0.6f * rr_unorm(q1)) * spacing);
                float a = w * (0.35f + 0.55f * rr_unorm(q3)) * (0.6f + 0.4f * strength) * sqrt(broken);
                float dist = length(to);
                float share = (1.0f - smoothstep(max(a - blur, 0.0f), a + blur, dist)) * min(a * a / (blur * blur), 1.0f) * laceLeft;
                if (share > o.lace.cover) {
                    // A spherical cap of contact radius a, read at this point.
                    float capR = a / sinT, rho = min(dist, a);
                    float2 toGlass = to.x * radial + to.y * along;
                    o.lace.cover = share;
                    o.lace.s.grad = -toGlass / max(dist, 1e-7f) * rho * rsqrt(max(capR * capR - rho * rho, 1e-12f));
                    o.lace.s.cover = 1.0f;
                    o.lace.s.radius = a * 1e3f;
                    o.lace.s.core = 1.0f - rho / a;
                }
            }
        }
        // A worn edge's smear (the cabin's wear, src/simulation/blade_wear.h): its rounded, nicked rubber no longer scrapes the film
        // down evenly and leaves it in ridges along the arc, a millimetre or a few apart - fixed along the blade (the rubber's own
        // wear), thicker where the edge pushed water. Too fine to resolve: a share of the pixel bends the view across the arc,
        // fading as that film dries.
        if (K.blade.y > 0.0f) {
            float filmUm = K.blade.z + K.blade.w * water;
            float smearLeft = saturate(1.0f - age * K.wipe.z / max(filmUm, 0.1f));
            uint rubber = truck * 31u + arm * 7u + 5u;
            float ridge = smoothstep(0.35f, 0.85f, 0.6f * ArcNoise(r / 0.006f, rubber) + 0.4f * ArcNoise(r / 0.0015f, rubber + 1u));
            // Along the arc it comes and goes with the water the edge met.
            float onArc = 0.7f + 0.3f * ArcNoise(ang * r / 0.05f, rubber + stroke * 2u + dir);
            o.smear = 0.7f * K.blade.y * ridge * onArc * smearLeft * (0.6f + 0.4f * saturate(water * 3.0f));
            o.smearSlope = 4.0f * filmUm * 1e-6f / 0.0015f;
            o.smearAcross = radial;
        }
        // Pitted glass (the cabin's wear, src/simulation/blade_wear.h): each pit keeps a droplet after the pass, as big as the
        // water there allowed, drying like the lace's droplets.
        float pitLeft = saturate(1.0f - age * K.wipe.z / (3.0f * kLineCrestUm));
        if (K.blade.x > 0.0f && water > 0.05f && pitLeft > 0.0f) {
            int2 pc = int2(floor(g / kPitCell));
            [unroll] for (int py = -1; py <= 1; ++py)
                [unroll] for (int px = -1; px <= 1; ++px) {
                    GlassPit pit = PitAt(pc.x + px, pc.y + py, K.blade.x, truck);
                    float a = max(pit.radius, 1e-6f) * sqrt(saturate(3.0f * water)) * (0.6f + 0.4f * pitLeft);
                    float2 to = g - pit.pos;
                    float dist = length(to);
                    float share = pit.radius > 0.0f ? (1.0f - smoothstep(max(a - blur, 0.0f), a + blur, dist)) * min(a * a / (blur * blur), 1.0f) * pitLeft : 0.0f;
                    if (share > o.lace.cover) {
                        float capR = a / sinT, rho = min(dist, a);
                        o.lace.cover = share;
                        o.lace.s.grad = -to / max(dist, 1e-7f) * rho * rsqrt(max(capR * capR - rho * rho, 1e-12f));
                        o.lace.s.cover = 1.0f;
                        o.lace.s.radius = a * 1e3f;
                        o.lace.s.core = 1.0f - rho / a;
                    }
                }
        }
    }
    return o;
}

// View depth (m) of this pixel's glass: what the water bends the view toward is read against it (ParallaxScale).
static float gZGlass = 0.0f;

// A ray bent by the water at the glass reaches what lies L behind the glass L x tan(bend) aside: seen from the eye, an angle
// of L / (distance of that thing) of the bend. The scene far away takes the whole bend; a wiper blade, a mirror's housing or
// the frame right behind the glass almost none. Bending by the full angle whatever lay there, drops 10-20 cm from a parked
// blade or the Volvo FH 2021's front mirror showed them, dark shards on the glass that came and went as the head moved (the
// user's screenshots, 2026-11-05). `offUv`: the bend's offset in uv for the far scene; returns its share for what lies there
// (1 for the cabin in front of the glass: the cabin-free source has filled it in).
float ParallaxScale(float2 uv, float2 offUv) {
    if (K.depth.w < 0.5f || gZGlass <= 0.0f || gZGlass > 1e8f) return 1.0f;
    // A translucent part of the vehicle right behind this glass (a tinted sun visor: not in the scene depth): the bent ray meets it
    // its distance x tan(bend) aside, that share of the far scene's offset - if it is still there at that place; past its edge the
    // ray goes on to the scene, as below.
    float oi = g_outside.SampleLevel(g_point, clamp(uv, 0.0015f, 0.9985f) * K.depthRect.xy + K.depthRect.zw, 0);
    if (oi > 0.0f) {
        float zO = 1.0f / oi;
        if (zO > gZGlass + 0.03f && zO < gZGlass + 1.5f) { // (beyond the glass: what lies on it or inside is not this)
            float share = (zO - gZGlass) / zO;
            float on = g_outside.SampleLevel(g_point, clamp(uv + offUv * share, 0.0015f, 0.9985f) * K.depthRect.xy + K.depthRect.zw, 0);
            if (on > 0.0f && abs(1.0f / on - zO) < 0.3f) return share;
        }
    }
    float2 at = clamp(uv + offUv, 0.0015f, 0.9985f);
    float zS = SceneViewDepth(g_depth.SampleLevel(g_point, at * K.depthRect.xy + K.depthRect.zw, 0));
    return zS > gZGlass ? saturate((zS - gZGlass) / zS) : 1.0f;
}

// What an unresolved cap lens shows: its surface tilts up to the contact angle, so it maps the whole cone of +-25 deg
// around the view direction (inverted) into its footprint. Averaged over the footprint that is a wide average of the
// scene above and below, with some light lost to the rim reflections - the milky look of misted glass in daylight.
float3 ConeAverage(float2 uv, float focalPx, float3 cabin) {
    float reach = 0.3f * focalPx * K.screen.w; // tan(~17 deg) in uv: the mean deviation over the cap
    float up = reach * ParallaxScale(uv, float2(0.0f, -reach)), down = reach * ParallaxScale(uv, float2(0.0f, reach));
    float3 c = SampleSceneSmooth(uv, 6.0f) * 0.4f;
    c += SampleSceneSmooth(float2(uv.x, max(uv.y - up, 0.0f)), 6.0f) * 0.3f;
    c += SampleSceneSmooth(float2(uv.x, min(uv.y + down, 1.0f)), 6.0f) * 0.3f;
    return lerp(c, cabin, 0.12f);
}

// Texel offset of `amount` vertical texels of view angle along the texel-space direction `dir`. Directions and lengths
// are measured in view angle: texels are not square when the game renders at an anisotropic scale (e.g. 1440x1080
// stretched to 16:9).
float2 AngularOffset(float2 dir, float amount) {
    float2 a = float2(dir.x * K.view.y, dir.y);
    float al = length(a);
    a = al > 1e-8f ? a / al : float2(0.0f, 0.0f);
    return float2(a.x / max(K.view.y, 1e-3f), a.y) * amount;
}

// Light reaching the eye through the water surface: Snell refraction at the water/air interface (n = 1.333), total
// internal reflection beyond the critical angle, Fresnel reflection of the dim cabin, small bright images of lights.
// `tapM`: the glass (m) one sample of the pixel's disc stands for; `footprint`: the glass (m) a screen pixel spans; `sheetShare`: how
// much of the sample is the water sheet's (its pixel is integrated, below).
// ---- micro droplets on the outside of the glass: the rain's mist and a drying film's last water, seen as droplets - each a small
// cap that shows the world behind it shrunk and turned over, with a dark rim and a glint - and clear glass between them. Drawn as a
// veil of their average before (the cone's average over up to 55 % of the glass), they read as condensation on the outside; the
// user, 2026-11-13: only the condensation INSIDE the glass is condensation, cleared by the air conditioning - outside, the rain and
// its micro droplets. Cells of kMicroCell on the glass, at most one droplet each, as many as the coverage the field holds asks for.
bool PerfOff(uint bit) { return ((uint)(K.perf.x + 0.5f) & bit) != 0u; } // (tests: SimOverrides::perfMask)
static const float kFrameShare = 0.7f;    // the frame's average over the outside's light (PSComposite: avg)
static const float kMicroCell = 0.0026f;  // m
static const float kMicroRMin = 0.00025f; // m: droplet radius
static const float kMicroRMax = 0.00075f;
float3 MicroDroplets(float2 g, float2 uv, float micro, float footprint, float2x2 glassToPx, float3 clear, float3 cabin, out float cover) {
    cover = 0.0f;
    // (the share of the cells holding a droplet: a field coverage of kMistCover, its cap, fills nine in ten)
    float density = saturate(micro / 0.55f) * 0.9f;
    float2 cellF = g / kMicroCell;
    int2 cell0 = (int2)floor(cellF);
    float best = 0.0f;
    float2 bestRel = float2(0.0f, 0.0f);
    float bestR = 1.0f;
    [unroll] for (int dy = -1; dy <= 1; ++dy)
        [unroll] for (int dx = -1; dx <= 1; ++dx) {
            int2 c = cell0 + int2(dx, dy);
            uint h = rr_hash2((uint)c.x * 73856093u, (uint)c.y * 19349663u);
            if (rr_unorm(h) >= density) continue;
            uint h2 = rr_hash(h), h3 = rr_hash(h2), h4 = rr_hash(h3);
            float r = lerp(kMicroRMin, kMicroRMax, rr_unorm(h4) * rr_unorm(h4)); // more small ones than large
            float2 centre = (float2(c) + 0.2f + 0.6f * float2(rr_unorm(h2), rr_unorm(h3))) * kMicroCell;
            float2 rel = g - centre;
            // (its edge antialiased over the pixel's footprint on the glass: smaller than a pixel, a droplet is its share of it)
            float aa = max(footprint, 1e-5f);
            float inside = saturate((r - length(rel)) / aa + 0.5f) * saturate(r / aa);
            if (inside > best) {
                best = inside;
                bestRel = rel;
                bestR = r;
            }
        }
    if (best <= 0.0f) return clear;
    cover = best;
    float t = saturate(length(bestRel) / bestR);
    // The cap images the world behind it turned over and shrunk: the scene read a few droplet radii away on the other side,
    // softened (a few millimetres of lens over a metre of view: no detail survives).
    float2 lensPx = mul(glassToPx, -bestRel * 3.0f);
    // (under the condensation: no sharper than the veil leaves the scene - gFogLod)
    float3 lens = g_scene.SampleLevel(g_linear, clamp(uv + lensPx * K.screen.zw, 0.0015f, 0.9985f), max(2.0f, gFogLod)).rgb;
    // Its rim bends the cabin's dark into view; a glint where the bright sky above reflects off the cap's upper side.
    float rim = smoothstep(0.55f, 1.0f, t);
    float3 drop = lerp(lens * 0.92f, cabin, rim * 0.7f);
    float2 glintRel = bestRel / bestR - float2(-0.3f, 0.35f);
    float glint = saturate(1.0f - length(glintRel) / 0.28f);
    // (the light it reflects: the outside's of the last seconds. The picture's upper middle, read before, is the sky with the head
    // ahead - 0.55 to 1.12 of that light, session e308 - and a pillar or the roof lining with it turned: 0.07 to 2.5.)
    float sky = K.fogAmbient.w > 0.5f && !PerfOff(8192u) ? Luma(K.fogAmbient.rgb) : Luma(SampleSceneSmooth(float2(0.5f, 0.2f), 6.0f));
    drop += sky * glint * glint * 0.6f;
    return lerp(clear, drop, best);
}

// The view ray on its pane, for the water's optics (common/drop_optics.hlsli): the ray as tangents in the pane's frame and that
// frame in view space. `on` 0: the surface's tilt alone, as before (a ray taken along the pane's normal; tests, `override perfmask
// 4096`, and a ray running along the pane).
struct PaneView {
    float2 tangent;
    float3 u, v, n;
    bool on;
};
float3 WaterColor(Surface s, float2 uv, float2x2 glassToPx, float focalPx, float3 cabin, float tapM, float footprint, float sheetShare, PaneView pv) {
    float slopeLen = length(s.grad);
    float tilt = atan(slopeLen);
    float cosT = cos(tilt);
    bool tir;
    float cosI, cosD, sinT2;
    float2 offTex;
    [branch] if (pv.on) {
        // The ray as the view has it: through the glass and the water at its own angle to the pane, out through the water's surface
        // (RefractThroughWater), and where the ray that leaves points in the picture - the Refraction setting scaling its turn. Seen
        // obliquely a drop's far side reflects from a lower tilt than its near side: the bright shoulder and the dark edge lie on the
        // sides a real drop shows them on, where the tilt alone drew them the same all round (the audit's V2, 2026-11-14).
        float2 outTan;
        tir = !RefractThroughWater(s.grad, pv.tangent, outTan, cosI);
        float2 t = pv.tangent + (outTan - pv.tangent) * K.optics.x;
        float3 d = pv.u * t.x + pv.v * t.y + pv.n;
        // (a ray turned out of the picture's reach: held at the picture's edge by the clamp below)
        float2 uvOut = float2(0.5f + 0.5f * d.x / (max(d.z, 0.02f) * FovTan().x), 0.5f - 0.5f * d.y / (max(d.z, 0.02f) * FovTan().y));
        offTex = (uvOut - uv) * K.screen.xy;
        cosD = saturate((1.0f + dot(outTan, pv.tangent)) * rsqrt((1.0f + dot(outTan, outTan)) * (1.0f + dot(pv.tangent, pv.tangent))));
        sinT2 = kWaterIndex * kWaterIndex * (1.0f - cosI * cosI);
    } else {
        float sinT = 1.333f * sin(tilt);
        tir = sinT >= 0.999f;
        float deviation = tir ? 0.0f : asin(sinT) - tilt;
        // The ray leaving the curved surface turns toward the drop axis (uphill = +gradient) and crosses it: the scene is
        // seen inverted. The in-glass direction maps to the screen through the inverse Jacobian of the homography.
        float2 dirGlass = slopeLen > 1e-6f ? s.grad / slopeLen : float2(0.0f, 0.0f);
        offTex = AngularOffset(mul(glassToPx, dirGlass), tan(deviation) * focalPx * K.optics.x);
        cosI = cosT;
        cosD = cos(deviation);
        sinT2 = sinT * sinT;
    }
    offTex *= ParallaxScale(uv, offTex * K.screen.zw);
    float2 ruv = clamp(uv + offTex * K.screen.zw, 0.0015f, 0.9985f);
    // The lens's magnification sets how blurred the world in it is: across the glass one sample stands for, the surface
    // tilts by its curvature x that size and the refracted ray turns by d(deviation)/d(tilt) as much - a spread of that
    // many pixels of scene squeezed into the sample. Read at the matching level the drop shows a smooth, minified,
    // inverted world (sharp in a broad flat body, soft in a small bead) instead of an undersampled one that crawls.
    float dDev = tir ? 4.0f : 1.333f * cosI * rsqrt(max(1.0f - sinT2, 0.05f)) - 1.0f;
    float aM = max(s.radius * 1e-3f, 0.5f * K.optics3.y);
    float kappa = sin(K.style.w) / (aM * max(cosT, 0.2f)); // d(tilt)/dx of a spherical cap of contact radius a (1/m)
    // A body wide enough to be resolved tells its own curvature: flat water is a far weaker lens than a cap of that size. The sheet's is
    // its own surface's (its waves and craters may curve more than a 15 mm cap).
    if (aM > 2.0f * K.optics3.y) kappa = min(kappa, s.curv);
    kappa = lerp(kappa, s.curv, sheetShare);
    float spreadPx = focalPx * K.optics.x * dDev * kappa * tapM / max(cosD * cosD, 0.1f);
    uint cw, ch, cleanMips;
    g_clean.GetDimensions(0, cw, ch, cleanMips);
    // The water sheet's sample is integrated over its part of the pixel: the scene it sees spreads over its own footprint on screen
    // (tapM / footprint px) plus the offset's change across it (spreadPx: the lens's folding), and the mip is picked from that spread
    // without the lens blur's sharpening bias. Where the waves and craters fold the refracted picture - the offset changing by a pixel
    // per pixel and more, on half of a pass's sheet - its three taps were read almost unfiltered (the spread taken from half the waves'
    // curvature, one mip sharper still): a grain at the pixel's scale with 1.3-2.9 times the clean scene's fine detail, and teeth at
    // sharp edges (the review's R3S-1). The blur that results is the rough surface's own: where it varies within a pixel the pixel sees
    // a spread of directions - also where it varies under the height map's texel: the sheet's sub-texel roughness (s.rough, the resolve's
    // churn of the impacts, the air's short ripples and the ripples a frame cannot show) refracts into a spread of its own, which joins the
    // footprint's (common/sheet_surface.hlsli SheetRoughSpread; the review's RV4-1). Drops keep the sharper read of their own lens (a
    // resolved cap shows a crisp, minified world).
    float lodDrop = log2(max(spreadPx, 1.0f)) + K.style.x;
    float sheetWidth = SheetRoughSpread(spreadPx + tapM / max(footprint, 1e-7f), s.rough, focalPx * K.optics.x, dDev, cosD);
    float lodSheet = log2(max(sheetWidth, 1.0f)) + max(K.style.x, 0.0f);
    float lodR = clamp(lerp(lodDrop, lodSheet, sheetShare), 0.0f, min((float)cleanMips - 1.0f, 6.5f));
    lodR = max(lodR, min(gFogLod, (float)cleanMips - 2.0f)); // (seen through the condensation: gFogLod)
    float3 refr;
    if (lodR < 2.0f) {
        refr = g_clean.SampleLevel(g_linear, ruv, lodR).rgb;
    } else {
        float l0 = floor(lodR);
        refr = lerp(SampleSceneSmooth(ruv, l0), SampleSceneSmooth(ruv, l0 + 1.0f), lodR - l0);
    }
    // (the reflection's share by the ray's own angle to the surface: with the view oblique, more on a drop's far side)
    float fresnel = 0.02f + 0.98f * pow(saturate(1.0f - cosI), 5.0f);
    float3 water = tir ? cabin : lerp(refr, cabin, saturate(fresnel * K.optics.z * 2.0f));
    water += refr * saturate(Luma(refr) - 0.55f) * K.optics.w * saturate(slopeLen * 1.5f);
    return water;
}

float4 DebugView(float view, float2 g, float2 uv, float zGlass, float mask) {
    float2 t = GlassToTex(g);
    float4 hc = g_height.SampleLevel(g_linear, t, 0);
    float4 f = g_field.SampleLevel(g_linear, FieldTex(g), 0);
    if (view < 1.5f) return float4(hc.x * 0.6f, hc.x * 0.9f, hc.x * 1.2f + hc.y * 0.15f, 1.0f);   // Height (+ coverage)
    if (view < 2.5f) return float4(saturate(f.x / 100.0f), saturate(f.x / 25.0f), saturate(f.x / 5.0f), 1.0f); // Film
    if (view < 3.5f) return float4(f.y, f.y, f.y, 1.0f);                                         // Micro
    if (view < 4.5f) return float4(mask, 1.0f - mask, 0.0f, 1.0f);                              // Mask
    if (view < 5.5f) {                                                                           // Glass UV checker
        float2 cell = floor(g / 0.1f);
        float chk = fmod(abs(cell.x + cell.y), 2.0f);
        return float4(frac(g.x / 0.5f) * 0.5f + 0.5f * chk, g.y / K.glass.y, chk, 1.0f);
    }
    return float4(K.glass.z, 0.0f, 1.0f - K.glass.z, 1.0f);                                      // Cover / visibility
}

static const float kHitReach = 0.3f; // m: a pane's plane must be met by the pixel's ray this close to its glass
static const float kSheetDrops = 10.0f; // um of film above the 6 um onset that still reads as droplets (beyond: a running sheet)
static const float kOffsetViewPx = 50.0f;  // DebugView::Offset: red is the refraction offset over this (px; total internal reflection
                                           // reads it) ...
static const float kOffsetViewMm = 1.0f;   // ... green the sheet's depth over this (mm; the driven sheet's 0.1-0.3 mm with headroom)
static const float kSheetJoin = 1.5f;   // s after a wiper pass for the drops landing on the wiped glass to join into a blurring
                                        // sheet (a choice: a blade at its fastest comes back within about 1 s)
static const float kRectMargin = 0.04f; // m: a point of glass this far beyond a pane's rectangle still belongs to it
static const float kCoverGap = 0.05f;   // m: an opaque surface this close behind game glass makes it a cover (see CoverGlass)
static const float kOnPlane = 0.04f;    // m: glass this close to a pane's plane is that pane's even with something right behind it
static const float kBendBand = 0.3f;    // m: the outer part of the windshield's half-width where its ends curve back to the pillars
static const float kWindowFlat = 0.015f; // m: a flat window's own glass lies this close to its plane (glass_calibration.cpp)
static const float kOffWindow = 0.2f;    // m: more than any distance a windshield keeps its glass at (kWindshieldBend)
// The drawn mapping's derivatives (MappingDerivatives): the glass depth may change per pixel as much as on a surface tilted 70 deg
// from the screen's plane (tan 70 deg; a step over 4.3 mm at 1.8 m is refused at 1080p with a 50 deg field of view, over 2.2 mm at
// 4K); a derivative over 1.5 times the plane's along a screen axis is a step in the quad; the footprint is held to 1/3 .. 1.3 of the
// plane's.
static const float kQuadTilt = 2.75f;
static const float kQuadStretch = 1.5f;
static const float kFootprintMin = 1.0f / 3.0f, kFootprintMax = 1.3f;

// The game's own camera this frame against the modelled one. The panes' planes and axes above come from a camera modelled
// on the telemetry's head; in motion the game draws from a camera that sways centimetres away from it, so the water drawn
// through the modelled camera slid off its glass and away from the blades (whose wall comes from the game, exact). The
// game's windshield pane is fixed in the cabin and its view matrix this frame is known (its drop draw, before this pass):
// a view-space point of the game's picture is carried into the modelled camera's view space before it is mapped onto a
// pane. Without the game's windshield this frame, or for an implausible gap (another pane, a stale copy), nothing moves.
// The correction as a rigid map from the game's view to the modelled one: p_model = R p_game + t (gR0..2 the rows of R).
// While the head turns, the telemetry's head (the modelled camera) runs ahead of the camera the game draws with, which eases
// after it: 0.03-0.38 m and up to 16 deg apart (session s112, the DAF XF Euro 6). Limited to 15 cm and 5 deg, the
// correction dropped out exactly then, and the water slid over the glass while the head turned and settled after it (the
// user: "the glass UV moves as the camera moves, as if searching for a fit"). The pane's identity (its half size) and a copy
// of this frame tell the game's windshield pane; past 0.6 m or 30 deg the game's camera is not in the cabin (the pause
// menu of 1.61 shows the truck from outside). A frame the game draws no drops in takes the map measured a few frames
// before (camHold): the game leaves its drop draws out now and then, and each such frame put the water back by the gap.
static bool gCorrect = false;
// (initialised: fxc refuses a path that may read them before CameraCorrection set them - the Contact view's BladeOverlay)
static float3 gR0 = float3(1.0f, 0.0f, 0.0f), gR1 = float3(0.0f, 1.0f, 0.0f), gR2 = float3(0.0f, 0.0f, 1.0f), gT = float3(0.0f, 0.0f, 0.0f);

void CameraCorrection() {
    gCorrect = false;
    gTanGame = false;
    if (K.gameView.y < 0.5f) return;
    if (K.gameView.y > 2.5f) {
        // The game's own camera, from the matrix it drew a mesh of the interior model with in this frame (the first constants of
        // that draw's vertex shader, copied behind the drop draws' slots: RainSystem::Impl::NoteCabinGlassDraw; x: their first
        // register). c0..c2 are the rows of model-to-view (x right, y up, z backward): the model's origin and axes in the game's
        // view, here with z forward. K.modelPane holds the same frame as the modelled camera sees it. Exact in every frame the
        // cabin's glass is drawn in - no pane, no rain, no limit on how far the two cameras are apart.
        uint cb = (uint)K.gameView.x;
        float4 m0 = g_gameConsts[cb], m1 = g_gameConsts[cb + 1], m2 = g_gameConsts[cb + 2];
        float3 cO = float3(m0.w, m1.w, -m2.w), cX = float3(m0.x, m1.x, -m2.x), cY = float3(m0.y, m1.y, -m2.y);
        float3 fO = K.modelPane[0].xyz, fX = K.modelPane[1].xyz, fY = K.modelPane[2].xyz;
        float3 cZ = cross(cX, cY), fZ = cross(fX, fY);
        gR0 = fX.x * cX + fY.x * cY + fZ.x * cZ;
        gR1 = fX.y * cX + fY.y * cY + fZ.y * cZ;
        gR2 = fX.z * cX + fY.z * cY + fZ.z * cZ;
        gT = fO - float3(dot(gR0, cO), dot(gR1, cO), dot(gR2, cO));
        // (rows that are no rotation: a copy that is not this frame's - nothing moves then, as without the correction)
        gCorrect = abs(dot(cX, cX) - 1.0f) < 0.01f && abs(dot(cY, cY) - 1.0f) < 0.01f && abs(dot(cX, cY)) < 0.01f;
        // The same draw's projection (c4, c5 its clip rows x and y, c7 the depth row = -c2: sim::DecodeCabinDraw): x_clip = ax x_view
        // + bx depth, so ax = c4 . c0 and tan(FOVx/2) = 1 / ax. The off-centre share (bx: the upscaler's jitter) is left out, as the
        // processor's projection leaves it out - the finished picture is the upscaler's, without it. Only one that is the picture's
        // (aspect within 3 %) and within a factor 5 of the processor's: a copy that is not this frame's, or another view, is not.
        [branch] if (gCorrect && K.gameView.z > 0.5f) {
            float4 c4 = g_gameConsts[cb + 4], c5 = g_gameConsts[cb + 5], c7 = g_gameConsts[cb + 7];
            float ax = dot(c4.xyz, m0.xyz), ay = dot(c5.xyz, m1.xyz);
            bool depthRow = abs(dot(c7.xyz, m2.xyz) + 1.0f) < 0.01f;
            bool scale = ax > 0.05f && ax < 20.0f && ay > 0.05f && ay < 20.0f;
            float2 t = float2(1.0f, 1.0f) / max(float2(ax, ay), 1e-3f);
            bool near = t.y > 0.2f * K.proj.y && t.y < 5.0f * K.proj.y && abs((t.x / t.y) / max(K.proj.x / K.proj.y, 1e-3f) - 1.0f) < 0.03f;
            gTanGame = depthRow && scale && near;
            gTan = gTanGame ? t : K.proj.xy;
        }
        return;
    }
    uint copied = (uint)K.gameView.x;
    float3 gO = 0.0f, gX = 0.0f, gY = 0.0f;
    bool found = false;
    float nearest = 1e9f;
    // (of two slots with that size - the two halves of a windshield in two, the Peterbilt 389 - the one nearer to where the
    // modelled camera sees the pane: the other half lies 0.77 m from it)
    // (the first six of the slots copied a frame, RainSystem::Impl::kGameSlots: a windshield drawn later than that takes the held map)
    [unroll] for (uint s = 0; s < 6; ++s) {
        uint b = s * 64u;
        float4 c0 = g_gameConsts[b], c1 = g_gameConsts[b + 1], c2 = g_gameConsts[b + 2];
        // Its view: x right, y up, -z forward; here z forward.
        float3 o = float3(c0.w, c1.w, -c2.w);
        float gap = dot(o - K.modelPane[0].xyz, o - K.modelPane[0].xyz);
        bool take = (copied & (1u << s)) != 0u && all(abs(g_gameConsts[b + 22].xy - K.gameView.zw) <= 0.005f) && gap < nearest;
        gX = take ? float3(c0.x, c1.x, -c2.x) : gX;
        gY = take ? float3(c0.y, c1.y, -c2.y) : gY;
        gO = take ? o : gO;
        nearest = take ? gap : nearest;
        found = found || take;
    }
    if (found) {
        float3 mO = K.modelPane[0].xyz, mX = K.modelPane[1].xyz, mY = K.modelPane[2].xyz;
        float3 gZ = cross(gX, gY), mZ = cross(mX, mY);
        // R = [mX mY mZ][gX gY gZ]^T, t = mO - R gO.
        gR0 = mX.x * gX + mY.x * gY + mZ.x * gZ;
        gR1 = mX.y * gX + mY.y * gY + mZ.y * gZ;
        gR2 = mX.z * gX + mY.z * gY + mZ.z * gZ;
        gT = mO - float3(dot(gR0, gO), dot(gR1, gO), dot(gR2, gO));
        gCorrect = length(gO - mO) < 0.6f && dot(gX, mX) > 0.866f && dot(gY, mY) > 0.866f; // within 0.6 m and 30 deg
        return;
    }
    if (K.gameView.y > 1.5f) {
        gR0 = K.camHold[0].xyz;
        gR1 = K.camHold[1].xyz;
        gR2 = K.camHold[2].xyz;
        gT = float3(K.camHold[0].w, K.camHold[1].w, K.camHold[2].w);
        gCorrect = true;
    }
}
float3 ToModel(float3 p) { return gCorrect ? float3(dot(gR0, p), dot(gR1, p), dot(gR2, p)) + gT : p; }
float3 ToModelDir(float3 d) { return gCorrect ? float3(dot(gR0, d), dot(gR1, d), dot(gR2, d)) : d; }
// View-space point of a model-space one (ToModel's inverse: its rotation is orthonormal).
float3 FromModel(float3 p) {
    if (!gCorrect) return p;
    float3 q = p - gT;
    return gR0 * q.x + gR1 * q.y + gR2 * q.z;
}
float3 FromModelDir(float3 d) { return gCorrect ? gR0 * d.x + gR1 * d.y + gR2 * d.z : d; }

// Where view-space point p lies on pane slot k (glass coordinates: x across from the bottom centre, y up the glass).
float2 PaneCoords(int k, float3 p) { return float2(dot(K.paneU[k].xyz, p) - K.paneU[k].w, dot(K.paneV[k].xyz, p) - K.paneV[k].w); }

// The windshield's glass past its rectangle's side ends: its ends curve back to the pillars and its corners reach out beyond a
// rectangle - the Scania Touring's top corner by the right pillar stayed a straight-cut strip without water or condensation, the
// condensation's own pass beside the panes gone ("pq aquela merda de canto está cortada???", the user, 2026-11-13). Up to kEndMargin
// past a side end the windshield's glass is its own, with the water carried in mirrored from inside the edge (PSComposite).
static const float kEndMargin = 0.15f; // m (src/graphics/rain_system.cpp widens the windshield's scissor by as much)
float SideMargin(int k) { return k == 0 ? kEndMargin : kRectMargin; }

// The windshield's glass past its rectangle's TOP where it bends back under a flat pane (a map the plugin learnt, K.paneDepth.w > 0;
// 2026-11-14 night). The pane leans back by its rake and the glass's ends turn back about an upright axis: a point of the glass
// that lies `off` behind the pane's plane lies up the pane by off times the rake's tangent as well, so the glass's top corners
// stand above the rectangle - by 11 cm on the Western Star 49X (23.6 cm behind a pane raked 25.6 deg), and the corner by the
// driver's pillar stayed a dry wedge on it, the 57X and the Freightliner Cascadia 2019 (session a338: 2.0 to 4.7 % of the view's
// glass with no pane). Up to kTopRise of what the map puts the glass behind the plane, kTopMost at most; none where the glass
// lies on its pane (the middle: nothing above the windshield is taken there), none under the game's own depth textures (their
// panes hold their glass).
static const float kTopRise = 0.8f;   // of the glass's distance behind the plane (the tangent of a rake of 38 deg)
static const float kTopMost = 0.22f;  // m
// (t19: red, the glass's distance off the pane over the map's range; green, of a map the plugin learnt, how much of the cell the
// views have shown - 0 a cell carried on from the seen ones: WindshieldGlassMap. The game's own depth textures have the red alone.)
Texture2D<float4> g_paneDepth : register(t19);
float WindshieldTopRise(float2 q) {
    if (!(K.paneDepth.w > 0.0f)) return 0.0f;
    float2 uv = float2(q.x / max(2.0f * K.paneRect[0].x, 1e-3f) + 0.5f, 1.0f - q.y / max(K.paneRect[0].y, 1e-3f));
    float off = g_paneDepth.SampleLevel(g_linear, saturate(uv), 0).r * K.paneDepth.x - K.paneDepth.z;
    return min(kTopRise * max(-off, 0.0f), kTopMost);
}
float TopMargin(int k, float2 q) { return kRectMargin + (k == 0 ? WindshieldTopRise(q) : 0.0f); }

bool OnPaneRect(int k, float3 p) {
    float2 q = PaneCoords(k, p);
    return abs(q.x) <= K.paneRect[k].x + SideMargin(k) && q.y >= -kRectMargin && q.y <= K.paneRect[k].y + TopMargin(k, q);
}

// Whether the game glass at this pixel (view depth glassZ) has an opaque surface right behind it: the cover of a screen or
// a gauge - the displays of camera mirrors on the pillars, the navigation and radio screens, the instrument dials - is
// glass drawn like the windows' (it is in the glass buffer), with the screen or the dial a few millimetres behind it.
// Through a window the outside lies far beyond (the outside mirrors 0.3 m and more). Only the frame a window is bonded to
// and a blade lying on it come that close (see CoverReach).
bool CoverGlass(float2 duv, float glassZ) {
    if (K.depth.w < 0.5f) return false;
    return SceneViewDepth(g_depth.SampleLevel(g_point, duv, 0)) - glassZ < kCoverGap;
}

// How far glass with an opaque surface right behind it (CoverGlass) may lie off pane k's plane and still be its glass: on a
// flat window, its plane (kOnPlane: the frame it is bonded to, a blade lying on it). The windshield's plane runs through its
// flat middle; its ends curve back by up to its bend over the outer kBendBand of its width and are bonded on the pillars,
// so there the allowance grows to the bend. Screen covers in the middle (the navigation and instrument displays) stay out.
float CoverReach(int k, float3 p) {
    if (K.paneRect[k].z < 0.5f) return kOnPlane;
    float fromEnd = K.paneRect[k].x - abs(PaneCoords(k, p).x);
    return lerp(K.paneRect[k].w, kOnPlane, saturate(fromEnd / kBendBand));
}

// Slot (in K.panePlane) of the pane whose plane lies nearest to the game glass seen at this pixel at view depth z, among
// the panes the pixel's ray meets near that glass (a pane seen edge-on cannot carry the curved glass at a pillar: the
// windshield gets it); -1 when no pane is within reach (gauge covers, mirrors' glass, other vehicles). Glass with an
// opaque surface right behind it (`cover`, see CoverGlass) only belongs to a pane it lies on (CoverReach). A pane whose
// own rectangle holds the point comes before one that reaches it only within kRectMargin: that one cannot draw it (its
// pass ends at its rectangle), and the glass, inside the other pane, went without water. The calibration gives each pane
// its extents by the same reach (src/simulation/glass_calibration.cpp, NearestMainPane).
// The door window's glass that slides inside fixed glass, by the mask learnt from the game's own raindrops on its pane (the MAN Lion's
// Coach's l_op_w: the sliding glass's front edge is curved, and a rectangle along the side left the tip of the fixed glass in front of
// it with the window - its water went down with the sliding glass, session sw11, 2026-11-12). Pane slot k's glass point q is fixed
// glass when the mask, laid where the CLOSED glass stands, has no sliding glass there: what the closed sliding glass does not cover in
// its pane's rectangle never is the window's - the window gives it up (the salon takes it), lowered or not, and it is no part of a
// lowered window's opening either. Outside the game pane's rectangle, the window's own rectangle decides as before.
Texture2D<float4> g_doorMaskL : register(t17);
Texture2D<float4> g_doorMaskR : register(t18);
bool OffSlidingGlass(int k, float2 q) {
    bool off = false;
    [unroll] for (int w = 0; w < 2; ++w) {
        if (K.doorMask[w].x < -0.5f || (int)(K.doorMask[w].x + 0.5f) != k) continue;
        float2 uv = float2((q.x - K.doorMask[w].y) / max(K.doorMask[w].z - K.doorMask[w].y, 1e-3f), (K.doorMaskV[w].x - q.y) / max(K.doorMaskV[w].y, 1e-3f));
        if (K.doorMask[w].w > 0.5f) uv.x = 1.0f - uv.x;
        if (K.doorMaskV[w].z > 0.5f) uv.y = 1.0f - uv.y;
        if (all(uv >= 0.0f) && all(uv <= 1.0f)) {
            float4 m = w == 0 ? g_doorMaskL.SampleLevel(g_linear, uv, 0) : g_doorMaskR.SampleLevel(g_linear, uv, 0);
            off = m.r < 0.5f;
        } else {
            off = K.doorMaskV[w].w > 0.5f;
        }
    }
    return off;
}

// The sliding glass's outline where the glass is NOW (the mask moved down by its travel): 1 its glass, 0 none - above its top edge
// (the opening), or past its curved edge. -1: pane slot k has no mask, or the point lies beside the mask (the rectangle decides).
// The lowered glass's top edge is its own then, slanted and curved as it is: the straight cut at the followed top left a wedge of the
// MAN Lion's Coach's glass without water, up to 5 cm at the front (session sw20, 2026-11-13).
float MovedSlidingGlass(int k, float2 q) {
    float m = -1.0f;
    [unroll] for (int w = 0; w < 2; ++w) {
        if (K.doorMask[w].x < -0.5f || (int)(K.doorMask[w].x + 0.5f) != k) continue;
        float2 uv = float2((q.x - K.doorMaskT[w].y - K.doorMask[w].y) / max(K.doorMask[w].z - K.doorMask[w].y, 1e-3f),
                           (K.doorMaskV[w].x - K.doorMaskT[w].x - q.y) / max(K.doorMaskV[w].y, 1e-3f));
        if (K.doorMask[w].w > 0.5f) uv.x = 1.0f - uv.x;
        bool upward = K.doorMaskV[w].z > 0.5f;
        if (uv.x < 0.0f || uv.x > 1.0f) continue;
        float vTop = upward ? 1.0f - uv.y : uv.y; // (0 at the glass's top)
        if (vTop < 0.0f) m = 0.0f;          // above its top edge
        else if (vTop > 1.0f) m = 1.0f;     // below its bottom: in the door
        else {
            float4 s = w == 0 ? g_doorMaskL.SampleLevel(g_linear, float2(uv.x, upward ? 1.0f - vTop : vTop), 0)
                              : g_doorMaskR.SampleLevel(g_linear, float2(uv.x, upward ? 1.0f - vTop : vTop), 0);
            m = s.r;
        }
    }
    return m;
}

// ---- A door window by the engine's own pane of its glass (K.doorMaskT[w].z, 2026-11-14) -----------------------------------
// The games shape the drops of a glass that opens with a mask laid on its pane - the glass's outline in the pane's rectangle
// (the vehicle's own mask_texture) - and move the pane with the glass. Both are the engine's own here: the mask its texture,
// the travel its pane's place against its closed place, read from its memory every frame. Nothing is read from the picture,
// and nothing moves in the simulation: the pane's water and condensation lie on the CLOSED glass, and each pixel is told
//   1: under the glass that opens, where it stands now - it shows the water of that point of the glass (its own place less the
//      travel), so the water and the veil ride with the glass, to its own curved edge;
//   2: in the opening the lowered glass leaves (inside its closed outline, not under it now) - no glass, nothing;
//   0: glass of the window's plane that never opens (beside the pane, or outside the mask: a vent window, the fixed glass a
//      sliding glass lies inside) - its water stands.
// (Before: the travel moved the whole measured rectangle's water, the vent window's with it - the Iveco Stralis, "o vidro
// auxiliar do lado abre junto, sendo que no original não abre", the user, 2026-11-14 - and the lowered glass was cut by an
// edge read from the picture, a rim rule and 6 cm at the sides.)
int EngineDoor(int k) {
    int found = -1;
    [unroll] for (int w = 0; w < 2; ++w)
        if (K.doorMask[w].x > -0.5f && (int)(K.doorMask[w].x + 0.5f) == k && K.doorMaskT[w].z > 0.5f) found = w;
    return found;
}

// The mask at window point q with the glass closed: 1 the glass that opens, 0 none (past the pane's rectangle: none).
float DoorMaskClosed(int w, float2 q) {
    float2 uv = float2((q.x - K.doorMask[w].y) / max(K.doorMask[w].z - K.doorMask[w].y, 1e-3f), (K.doorMaskV[w].x - q.y) / max(K.doorMaskV[w].y, 1e-3f));
    if (K.doorMask[w].w > 0.5f) uv.x = 1.0f - uv.x;
    if (K.doorMaskV[w].z > 0.5f) uv.y = 1.0f - uv.y;
    if (any(uv < 0.0f) || any(uv > 1.0f)) return 0.0f;
    uv = clamp(uv, 0.004f, 0.996f); // (half a texel of a 128 texel mask: no blend across its border, whatever the sampler wraps)
    float4 m = w == 0 ? g_doorMaskL.SampleLevel(g_linear, uv, 0) : g_doorMaskR.SampleLevel(g_linear, uv, 0);
    return m.r;
}

// The mask is the game's outline of the glass one sees THROUGH: on a coach it ends where the rubber on the glass's rim begins (the
// Volvo 9700's driver glass carries a black strip 2-3 cm high along its top, the Scania Touring's a dithered one), and the game's
// own drops stop there. Its edge is therefore the water's and the veil's edge - not the glass's as the game draws it, which
// includes that rubber: with the mask's edge pushed out 8 mm to meet the drawn glass (session e301) the veil lay on the Volvo's
// rubber, in the steps of the mask's texels ("condensação e chuva onde não devia", the user watching session e302). The texture
// bound here is the game's mask made smooth beforehand (game::SmoothGlassMask: four times the texels, blurred by 1.25 of them), so
// its half level is a clean line where the 128 texel original gave stairs 3 to 6 mm high; the cover fades over kDoorSoft about it.
static const float2 kDoorSoft = float2(0.40f, 0.60f);

// `cover`: how much of this point's glass carries water and condensation - the glass that opens where it stands now, plus the
// glass round its closed outline that never opens; none in the opening. `shift`: to the point of the closed glass whose water
// the pixel shows (the glass that opens rides with its water; the glass beside it stands).
// The glass of window pane k that never opens, at pane point q: by the game's own masks of the panes joined to the window, baked
// over the pane's rectangle (K.doorMaskT[w].w 2: t20/t21, RainSystem::Impl::UpdateEngineDoors) - a coach's fixed glass has a mask
// that leaves out the sliding glass's place and the rubber between the two, and what the door glass's own mask leaves out of
// its pane is rubber and frame. 1 where no mask tells (as before: the game's glass there is the window's).
Texture2D<float4> g_fixedMaskL : register(t20);
Texture2D<float4> g_fixedMaskR : register(t21);
float FixedGlassAt(int w, int k, float2 q) {
    if (K.doorMaskT[w].w < 1.5f) return 1.0f;
    float2 uv = float2(q.x / max(2.0f * K.paneRect[k].x, 1e-3f) + 0.5f, 1.0f - q.y / max(K.paneRect[k].y, 1e-3f));
    if (any(uv < 0.0f) || any(uv > 1.0f)) return 1.0f;
    float4 m = w == 0 ? g_fixedMaskL.SampleLevel(g_linear, uv, 0) : g_fixedMaskR.SampleLevel(g_linear, uv, 0);
    return smoothstep(kDoorSoft.x, kDoorSoft.y, m.r);
}

int EngineDoorGlass(int w, int k, float2 q, out float2 shift, out float cover) {
    float2 t = float2(K.doorMaskT[w].y, -K.doorMaskT[w].x); // where the glass stands from its closed place (glass x, y)
    float moving = smoothstep(kDoorSoft.x, kDoorSoft.y, DoorMaskClosed(w, q - t)); // the glass that opens, where it is now
    float closed = smoothstep(kDoorSoft.x, kDoorSoft.y, DoorMaskClosed(w, q));     // its closed outline: the opening it leaves
    // (closed, with no mask of the fixed glass, the two are one and the sum is 1 across the outline: no line where fixed glass
    // meets the glass that opens)
    cover = saturate(moving + FixedGlassAt(w, k, q) * (1.0f - closed));
    bool rides = moving >= 0.5f;
    shift = rides ? -t : float2(0.0f, 0.0f);
    return rides ? 1 : (closed > 0.5f ? 2 : 0);
}

// The rim of the glass that opens: glass the game draws within kDoorRim outside the mask's outline, where the glass stands now.
// Two things lie there. Rubber on the glass's own edge - black, part of the glass as the game draws it (the Volvo 9700: the
// picture under it read 2 of 255 at the median, 7 at the 90th percentile, against 22 and more for the daylight in the opening
// beside it, session e302) - which carries neither water nor veil. Or clear glass: the Scania Touring's mask ends up to a
// centimetre inside its glass's rounded corner and top edge, and without the rim a sliver of the glass stayed clear there
// (session e301). Told by what the pixel shows against the glass beside it (PSComposite): darker than kSeeThrough where that
// glass shows the daylight is the rubber. (Where the glass beside it is as dark - at night, under a bridge, a dark thing
// across the edge - the rim is taken for glass and veiled like it: on black rubber in a black picture the veil's own light,
// next to nothing then, is all that shows. Until 2026-11-14 the pixel's own darkness decided, and at night the whole rim went
// without veil.) Rubber also runs along the edge: dark a centimetre up and down the rim as well - a thin dark thing of the
// scenery across the rim is not (session e315).
// (The rubber of the CLOSED glass, and of the fixed glass beside it, is told by the game's masks themselves: FixedGlassAt. A rule
// by the picture's darkness was tried there for a session, e305: it caught the stretch of rubber within its reach of the mask
// and left the rest grey, a black piece with cut ends under the window's frame.)
// Straight above the mask the rim reaches as far as a glass stands in its frame's channel while it is closed (kDoorChannel): the
// mask is the CLOSED glass's outline, and the band of glass above it comes out of the channel as the glass goes down. The Iveco
// Stralis showed 4 cm of it: clear glass along the lowered glass's top, the veil ending below it with the mask's rounded corners
// (session e305 - "a condensação continua com o problema de ganhar cortes ... quando abre o vidro", the user). Glass the model
// leaves stretched along the opening's frame (the Scania 113H's strip) lies farther from the lowered glass than that and stays
// out, as the opening does.
// How far the rim reaches was 8 mm, the Touring's centimetre in mind. A truck's mask may end well inside its clear glass: the
// Scania R's door glass showed a strip 1 to 2.5 cm wide along its rear edge with neither veil nor water, cut in the steps of the
// mask ("cortes na condensação de janela de alguns caminhões, inclusive a própria chuva", the user's picture, 2026-11-14). The
// rim is now looked for in four steps of that reach (3.2 cm); what it may take is still only glass of this pane the game draws
// and one sees through (`override perfmask 16384`: the one step, as before).
// ALONG the pane the rim is looked for four times as far (kDoorRimStepsAlong steps, the ones past kDoorRimSteps twice as long:
// 12.8 cm): an American truck's mask ends well inside its clear glass toward the front pillar - the International 9900i's by
// about 7 cm, the Volvo VNL 2018's in a wedge along its leaning pillar - and the strip past the 3.2 cm stayed dry on the driver's
// window of the 9900i, the VNL 2018, the VNR and the Freightliner Cascadia 2019 (sessions a338 and a339, tools/gg_check.py: 1.0
// to 2.6 % of the view's glass held by the pane and dry; a wider rectangle changed nothing - the strip lies inside the pane, where
// only the mask tells the glass; with 9.6 cm, session a340, the 9900i's went to 0.1 % and the VNL's to 1.2 %). Up and down the
// reach stays while the glass is lowered: above it lies the glass the model leaves stretched along the frame.
static const float kDoorRim = 0.008f;      // m: one step
static const int kDoorRimSteps = 4;
static const int kDoorRimStepsAlong = 10;
static const float kDoorChannel = 0.055f;  // m
static const float kSeeThrough = 0.004f;   // of the picture's white, linear (13 of 255)
// `toGlass`: from this point to the nearest point found under the mask (pane metres) - the glass one sees through beside it,
// which tells what this point shows from the rubber (PSComposite).
bool DoorGlassRim(int w, float2 q, out float2 shift, out float2 toGlass) {
    float2 t = float2(K.doorMaskT[w].y, -K.doorMaskT[w].x);
    shift = -t;
    float2 c = q - t;
    toGlass = float2(0.0f, 0.0f);
    bool found = false;
    bool oneStep = PerfOff(16384u);
    // (a closed glass has no opening above it and no glass stretched along a frame: up and down the rim is then looked for as far
    // as along the pane - the Volvo VNL 2018's mask ends 4 to 5 cm under its glass's top)
    bool closedNow = abs(t.x) + abs(t.y) < 0.002f;
    // (a loop that stops at the first hit: unrolled, the reach's 40 mask reads ran for every pixel of the rim - fxc evaluates both
    // sides of && - and the composite's shaders took ten minutes to compile)
    int steps = oneStep ? 1 : kDoorRimStepsAlong;
    [loop] for (int r = 1; r <= steps && !found; ++r) {
        // (steps of kDoorRim as far as kDoorRimSteps, of twice that beyond)
        float reach = kDoorRim * (float)(r <= kDoorRimSteps ? r : kDoorRimSteps + 2 * (r - kDoorRimSteps));
        bool upDown = r <= kDoorRimSteps || closedNow; // (up and down kDoorRimSteps only while the glass is lowered)
        [unroll] for (int k = 0; k < 4; ++k) {
            float2 d = k == 0 ? float2(reach, 0.0f) : (k == 1 ? float2(-reach, 0.0f) : (k == 2 ? float2(0.0f, reach) : float2(0.0f, -reach)));
            [branch] if (!found && (k < 2 || upDown)) {
                if (DoorMaskClosed(w, c + d) > 0.5f) {
                    toGlass = d;
                    found = true;
                }
            }
        }
    }
    [loop] for (int s = 1; s <= 4 && !found; ++s) {
        float2 d = float2(0.0f, -kDoorChannel * 0.25f * (float)s);
        if (DoorMaskClosed(w, c + d) > 0.5f) {
            toGlass = d;
            found = true;
        }
    }
    return found;
}

// The window pane k keeps the fixed glass of its rectangle (K.doorMaskT[w].w): no other pane has it.
bool KeepsFixedGlass(int k) {
    int w = EngineDoor(k);
    return w >= 0 && K.doorMaskT[w].w > 0.5f;
}

// Glass the game draws through a dithered part in front of it - a window's rubber drawn every other pixel over the glass's edge (the
// Scania Touring's driver window: water and drops showed in its dots, "deixa passar gota na parte de borracha", the user, 2026-11-13):
// a pixel of glass with fewer than three of its four neighbours glass. A straight edge of solid glass loses no pixel (one neighbour
// missing), only the one at a corner.
bool DitheredGlass(float2 duv) {
    uint gw, gh;
    g_glass.GetDimensions(gw, gh);
    float2 tx = 1.0f / float2(max(gw, 1u), max(gh, 1u));
    uint around = (g_glass.SampleLevel(g_point, duv + float2(tx.x, 0.0f), 0).y > 0.0f ? 1u : 0u) +
                  (g_glass.SampleLevel(g_point, duv - float2(tx.x, 0.0f), 0).y > 0.0f ? 1u : 0u) +
                  (g_glass.SampleLevel(g_point, duv + float2(0.0f, tx.y), 0).y > 0.0f ? 1u : 0u) +
                  (g_glass.SampleLevel(g_point, duv - float2(0.0f, tx.y), 0).y > 0.0f ? 1u : 0u);
    return around < 3u;
}

bool InPaneRect(int k, float3 p) {
    float2 q = PaneCoords(k, p);
    return abs(q.x) <= K.paneRect[k].x && q.y >= 0.0f && q.y <= K.paneRect[k].y;
}

// The windshield's glass by the game's own depth texture of its pane (K.paneDepth, 2026-11-14): how far the glass lies beyond the
// pane's plane at pane point q (m, + away from the cabin). A coach's windshield wraps round to its pillars under a flat pane -
// the Scania Touring's glass lies up to 0.39 m from its pane, the Volvo 9700's ends a forearm behind its middle -, and the game
// shapes its own drops by this map. The windshield's glass is the game's glass within kDepthGlassReach of where the map puts
// it: all of it at once, in any view - where a plane with a reach took the middle, and its ends only as far as a view had
// measured them to leave the plane ("o ônibus volvo faltando um puta pedação", the user's picture of 2026-11-14: the glass
// from the windshield's end round to the pillar with no pane).
// (g_paneDepth, t19: declared above, with WindshieldTopRise)
static const float kDepthGlassReach = 0.08f; // m: the map's own grain (8 bits over its range, a centimetre a texel) and the model's
// (K.paneDepth.w > 0: a map the plugin learnt from the views for a pane the game gives none - an American conventional's windshield
// curving back to its pillars under a flat pane, src/graphics/rain_system.cpp LearntBend - and the reach by it)
float DepthGlassReach() { return K.paneDepth.w > 0.0f ? K.paneDepth.w : kDepthGlassReach; }
// A learnt map's cells no view has shown yet are carried on from the seen ones (RainSystem::Impl::BuildWindshieldBend): a guess.
// The glass there is taken within kLearntUnseenReach of it - the reach the windshield's ends had before the map, EndReach - and
// within the map's own reach once a view has shown the cell. With the one reach everywhere, the strip of the Volvo FH's
// windshield by the right pillar had no pane in a headset until a view had taught the map that end (session v348: 1.3 % of
// the view's glass, where the rule before the map held it from the first frame).
static const float kLearntUnseenReach = 0.25f; // m
// x: how far the glass lies off the pane's plane at pane point q (m, + away from the cabin); y: the reach about it.
float2 WindshieldGlassMap(float2 q) {
    float2 uv = float2(q.x / max(2.0f * K.paneRect[0].x, 1e-3f) + 0.5f, 1.0f - q.y / max(K.paneRect[0].y, 1e-3f));
    if (K.paneDepth.y > 0.5f) uv.x = 1.0f - uv.x;
    float4 m = g_paneDepth.SampleLevel(g_linear, saturate(uv), 0);
    float reach = K.paneDepth.w > 0.0f ? lerp(kLearntUnseenReach, K.paneDepth.w, saturate(m.g)) : kDepthGlassReach;
    return float2(m.r * K.paneDepth.x - K.paneDepth.z, reach);
}
float WindshieldGlassOff(float2 q) { return WindshieldGlassMap(q).x; }

// ---- The windshield's glass past its plane's reach, where it runs on from the pane's own glass (2026-11-15) ------------------------
// On most trucks the game gives the windshield's flat pane no depth texture, and the glass at its ends and top corners curves back
// toward the cabin farther than the plane's reach: the Western Star 49X's lies 23.6 cm behind a pane raked 25.6 deg, its corners 11 cm
// above the rectangle (session a338). From 2026-11-14 a map learnt from the views holds that glass (src/graphics/rain_system.cpp
// LearntBend), and its guesses for the cells no view had shown ran on past the pillar over the door glass: a crescent of the Mercedes
// New Actros 2014's right door window took the windshield's water (the user's report of 2026-11-15 09:18, session e361; a flat
// window that holds the point on its own plane now keeps it - flatOwner, NearestPaneOr). The way another rain mod tells its glass
// (the design notes), done here with the plugin's own data, is the A/B of that map (`override learntbend 0` with
// `override panelink 1`): glass far off the plane is the windshield's only where it runs on, as one surface, to the pane's own glass.
// Glass no pane holds by the rules above (or a flat window holds only off its own plane), toward the cabin as far as K.cabinReach.z
// (0: off) or above the rectangle's top by LinkTopRise, is the windshield's when a walk over the picture, from its pixel toward
// where the pane's middle shows, meets glass the plane's own reach holds inside the rectangle:
//  - a reading every kLinkStep of the pane (as it shows at this glass's distance from the plane): each must be the same surface
//    as the reading before it - where the last two readings put it, within kLinkJump and kLinkBend times the way between their
//    feet on the pane (the first one: within kLinkJump and a slope of kLinkSlope);
//  - no more than kLinkMisses readings in a row without it - no glass, or other glass (a blade, an arm, the stem of a mirror, a
//    screen in front of the glass; a pillar or the dashboard's hood is wider);
//  - a surface standing ACROSS the pane - a door window's glass behind the pillar - gives readings whose feet do not get on along
//    the pane while their distance from it changes: kLinkStalls of them in a row and it is not the windshield;
//  - the glass it meets must not lie on a flat window's own plane inside that window's rectangle (the Actros's pane is 2.85 m
//    wide, and the first 20 cm of its door glass lie within the windshield plane's reach, inside its rectangle);
//  - a walk that leaves the picture runs on only after two good readings, the last of them the one before the edge: the
//    windshield's end at the picture's edge keeps its water while the head turns, a door's glass there takes none.
// Glass with something right behind it (`tight`: a cover by CoverGlass, or anything nearer than kLinkBehind behind it) must be the
// very sheet (kLinkJumpTight, and not one reading without it on the way): the windshield's black band over the pillar and the glass
// in front of a blade run on from its clear glass to the millimetre; an instrument's cover or a screen stands centimetres in front of
// it, the cluster's hood between them.
// Glass a flat window holds ON its own plane is never asked (the door crescent cannot come back this way). Not under the game's own
// depth texture: its map holds its glass.
static const float kLinkStep = 0.025f;      // m along the pane between two readings
static const int kLinkSteps = 40;           // readings at most (about 1 m)
static const int kLinkMisses = 3;           // readings in a row without the surface that the walk may cross
static const int kLinkStalls = 3;           // readings in a row that did not get on along the pane: a surface across it
static const float kLinkJump = 0.04f;       // m a reading may lie from where the surface was expected
static const float kLinkJumpTight = 0.012f; // ... of glass with something right behind it
static const float kLinkSlope = 1.5f;       // the first reading: m per metre between the feet (a slope of 56 deg), none known yet
static const float kLinkBend = 0.5f;        // the next ones: m per metre between the feet off the slope the last two gave
static const float kLinkAcross = 5.0f;      // a reading that leaves the plane this many times as fast as its foot gets on stands across the pane
static const float kLinkBehind = 0.25f;     // m of view depth: glass with something nearer than this behind it is walked tight
static const float2 kLinkRise = float2(0.03f, 0.08f); // m behind the plane: from .. to where the rise above the top comes in
float LinkReach() { return K.cabinReach.z; }
// How far off its plane the windshield's own glass may lie at pane point q: its bend in the middle, EndReach over its ends (NearestPaneOr).
float WindshieldOffPlane(float2 q) { return lerp(EndReach(), K.paneRect[0].w, saturate((K.paneRect[0].x - abs(q.x)) / kBendBand)); }
// How far above the rectangle's top the windshield's glass may stand where it lies d off the plane (+ away from the cabin): a pane
// leans back by its rake and its glass's ends turn back about an upright axis, so glass behind the plane stands up the pane as well
// (WindshieldTopRise's rule, by the point's own distance; none on glass within kLinkRise.x of the plane - a flat windshield a few
// centimetres behind its pane keeps its water as it was).
float LinkTopRise(float d) { return min(kTopRise * max(-d, 0.0f), kTopMost) * smoothstep(kLinkRise.x, kLinkRise.y, -d); }
// Whether model-space point p lies on a flat window's own plane (kOnPlane), inside its rectangle and margin: that window's glass.
bool OnFlatPanesGlass(float3 p) {
    bool on = false;
    int slots = (int)(K.paneInfo.y + 0.5f);
    [loop] for (int k = 1; k < slots && !on; ++k) {
        float2 q = PaneCoords(k, p);
        on = K.paneRect[k].z < 0.5f && abs(dot(K.panePlane[k].xyz, p) - K.panePlane[k].w) < kOnPlane &&
             abs(q.x) <= K.paneRect[k].x + kRectMargin && q.y >= -kRectMargin && q.y <= K.paneRect[k].y + kRectMargin;
    }
    return on;
}
// Whether the glass this pixel (ndc) shows at model-space point p, dPlane off the windshield's plane (+ away from the cabin), runs on
// to the pane's own glass. `tight`: glass with something right behind it - the very sheet only.
bool WindshieldLinked(float3 p, float dPlane, float2 ndc, bool tight) {
    float3 U = K.paneU[0].xyz, V = K.paneV[0].xyz, N = K.panePlane[0].xyz;
    float h = K.paneRect[0].y;
    float2 q = PaneCoords(0, p);
    float2 middle = float2(0.0f, 0.5f * h);
    float len = length(middle - q);
    float2 dir = (middle - q) / max(len, 1e-4f);
    // The walk's step in the picture: where a point of the pane a step on toward its middle, as far off the plane as this glass, shows.
    float3 origin = N * K.panePlane[0].w + U * K.paneU[0].w + V * K.paneV[0].w; // the plane's point at pane point (0, 0)
    float3 vB = FromModel(origin + U * (q.x + dir.x * kLinkStep) + V * (q.y + dir.y * kLinkStep) + N * dPlane);
    float2 uv = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
    float2 stepUv = float2(0.5f + 0.5f * vB.x / max(vB.z * FovTan().x, 1e-6f), 0.5f - 0.5f * vB.y / max(vB.z * FovTan().y, 1e-6f)) - uv;
    float px = length(stepUv * K.screen.xy);
    stepUv *= max(1.0f, 1.5f / max(px, 1e-3f)); // (a pixel and a half at least)
    float jump = tight ? kLinkJumpTight : kLinkJump;
    float2 qL = q;      // the last reading of the surface: its foot on the pane,
    float dL = dPlane;  // its distance from the plane,
    float slope = 0.0f; // and how that distance changed along the walk between the last two (m per m)
    bool sloped = false;
    int misses = 0, stalls = 0, good = 0;
    bool linked = false, lastGood = false, done = len < kLinkStep || vB.z <= 0.05f || px < 1e-3f;
    [loop] for (int s = 1; s <= kLinkSteps && !done; ++s) {
        float2 uv2 = uv + stepUv * (float)s;
        if (any(uv2 < 0.0f) || any(uv2 > 1.0f)) {
            linked = lastGood && good >= 2 && misses == 0; // (out of the picture)
            done = true;
        } else {
            float gy = g_glass.SampleLevel(g_point, uv2 * K.depthRect.xy + K.depthRect.zw, 0).y;
            float z2 = gy > 0.0f ? 1.0f / gy : 1e9f;
            float3 g2 = ToModel(float3((uv2.x * 2.0f - 1.0f) * FovTan().x, (1.0f - uv2.y * 2.0f) * FovTan().y, 1.0f) * min(z2, 1e3f));
            float d2 = dot(N, g2) - K.panePlane[0].w;
            float2 q2 = PaneCoords(0, g2);
            float2 dq = q2 - qL;
            float got = dot(dq, dir); // how far this reading got on along the pane
            float off = abs(d2 - dL - (sloped ? slope * got : 0.0f));
            if (z2 >= kMaxCabinGlass || off > jump + (sloped ? kLinkBend : kLinkSlope) * length(dq)) {
                misses += 1; // (no glass, or other glass)
                lastGood = false;
                // (tight: the very sheet has no gap. The top of the MAN TGX Euro 6's instrument cover, its glass a steep slope, ran on
                // over the cluster's hood - three readings without glass - to the windshield beyond by that slope's guess, and the
                // cover took drops: session e363)
                done = misses > (tight ? 0 : kLinkMisses);
            } else {
                bool stalled = got < 0.002f || abs(d2 - dL) > kLinkAcross * got;
                stalls = stalled ? stalls + 1 : 0;
                if (stalls >= kLinkStalls) {
                    done = true; // (a surface across the pane)
                } else if (!stalled && abs(d2) <= WindshieldOffPlane(q2) && abs(q2.x) <= K.paneRect[0].x && q2.y >= 0.0f && q2.y <= h) {
                    linked = !OnFlatPanesGlass(g2);
                    done = true;
                }
                if (!stalled && got >= 0.005f) {
                    slope = clamp((d2 - dL) / got, -2.5f, 2.5f);
                    sloped = true;
                }
                lastGood = !stalled;
                good += stalled ? 0 : 1;
                qL = q2;
                dL = d2;
                misses = 0;
                done = done || dot(middle - q2, dir) <= 0.0f; // (past the pane's middle, and none of its own glass met)
            }
        }
    }
    return linked;
}

// `link`: the windshield's glass past its plane's reach (above) - 1: taken where it runs on to the pane's own glass (WindshieldLinked:
// the pixel's own decision); 2: glass no pane holds taken wherever it may lie, the walk left out (the readings of a pixel's neighbours,
// PaneGlassAt, and the glass in front of a blade: dozens of reads a call otherwise); 0: none. `linked`: the windshield took this
// point that way.
int NearestPaneOr(float2 ndc, float z, bool cover, int link, out bool inOpening, out bool linked) {
    float3 ray = float3(ndc.x * FovTan().x, ndc.y * FovTan().y, 1.0f); // view space: x right, y up, z forward (depth 1)
    float3 p = ToModel(ray * z);
    float3 eye = ToModel(float3(0.0f, 0.0f, 0.0f)), dir = ToModelDir(ray); // the ray in the modelled camera's view
    // A lowered door window: the game's glass does not leave its opening whole - a rim of it stays stretched along the frame
    // (the Scania 113H: a strip up the front of the opening and a line along its top). Seen from the driver's seat that strip lies
    // off the window's plane and at the windshield's end, within the reach the windshield has there for its own curved glass:
    // the windshield's pass drew its water on it (session 142e: the GameGlass view showed pane 0 on it). Glass in the opening
    // of a lowered window - inside its rectangle, above its glass's top edge, within 12 cm of its plane - is no pane's.
    inOpening = false;
    [unroll] for (int w = 1; w <= 2; ++w) {
        float top = w == 1 ? K.paneLowered.x : K.paneLowered.y;
        // Not in that window's own pass: its tracker reads the glass's edge from what this function calls its glass, and must not
        // be told by its own estimate where that glass ends (the pass leaves the rim dry by the top edge's shape instead).
        if (top <= 0.0f || top > 999.0f || w >= (int)(K.paneInfo.y + 0.5f) || w == (int)(K.paneInfo.x + 0.5f)) continue;
        float2 q = PaneCoords(w, p);
        // (a sliding glass with a mask: the opening is what the moved outline does not cover - its own top edge, not a straight line)
        float moved = MovedSlidingGlass(w, q);
        bool above = moved >= 0.0f ? moved < 0.5f : q.y > top + 0.012f;
        if (abs(q.x) <= K.paneRect[w].x + kRectMargin && above && q.y <= K.paneRect[w].y + kRectMargin &&
            abs(dot(K.panePlane[w].xyz, p) - K.panePlane[w].w) < 0.12f && !OffSlidingGlass(w, q))
            inOpening = true;
    }
    int best = -1;
    float bestScore = 1e9f;
    // (a flat window holding the point on its own plane and within its rectangle - its margin included -, and whether the windshield
    // won it by the map it learnt: below)
    int flatOwner = -1;
    float flatBest = 1e9f;
    bool bestByLearntMap = false;
    // (the flat window that holds the point inside its own rectangle - its margin left out - nearest its plane, and whether the
    // windshield won it by the game's OWN depth texture, how far from where that map puts its glass: below)
    int flatInside = -1;
    float flatInsideD = 1e9f;
    bool bestByGameMap = false;
    float bestD = 1e9f;
    [unroll] for (int k = 0; k < (int)kPaneSlotsK; ++k) {
        // (performance, 2026-11-17: two of `accepted`'s tests need nothing of the body - a slot past the live ones, a point outside
        // the slot's rectangle - and every result below is written only for an accepted slot, so a slot failing either is skipped
        // whole: the same result for every pixel, without the body's arithmetic for the slots whose rectangles the point is not in)
        [branch] if (k >= (int)(K.paneInfo.y + 0.5f)) continue;
        // (fixed glass beside a glass that opens is not that window's - unless no other pane has it: KeepsFixedGlass)
        if (OffSlidingGlass(k, PaneCoords(k, p)) && !KeepsFixedGlass(k)) continue;
        [branch] if (!OnPaneRect(k, p)) continue;
        // (the windshield under a pane with a depth texture: the glass's distance from where the game's own map puts it)
        bool byDepth = k == 0 && K.paneDepth.x > 0.0f;
        float dPlane = dot(K.panePlane[k].xyz, p) - K.panePlane[k].w;
        float2 byMap = float2(0.0f, kDepthGlassReach);
        [branch] if (byDepth) byMap = WindshieldGlassMap(PaneCoords(k, p));
        float d = byDepth ? abs(dPlane - byMap.x) : abs(dPlane);
        float rn = dot(K.panePlane[k].xyz, dir);
        float hitError = abs(rn) > 1e-6f ? abs((K.panePlane[k].w - dot(K.panePlane[k].xyz, eye)) / rn - z) * length(ray) : 1e9f;
        // The windshield keeps the glass of its curved ends however obliquely they are seen: its own rectangle decides,
        // as it does for every pane; the ray test keeps the curved glass off a side window seen edge-on.
        // Glass farther off a pane's plane than its own glass can lie (the windshield: its bend; flat windows: the camera's
        // error) is not its glass - the instrument display's cover, under the windshield and inside its outline, is the
        // case in point; a cover off the glass is no pane's glass however close (a camera mirror's display on a pillar).
        // Glass on a flat window's own plane (within kWindowFlat) just past its measured rectangle stays that window's
        // (no water there, as before, rather than the windshield's water projected onto it at right angles) unless the
        // pane whose rectangle holds it lies within kOnPlane of it as well; glass off the window's plane - the
        // windshield's curved end beside the door - goes to the pane whose rectangle holds it. Off its plane a window takes
        // glass only when the windshield does not: a window that narrows toward the front points its plane at that curved
        // end, nearer to it than the windshield's, and its rectangle took a strip of the windshield, with a straight edge.
        bool flatPane = K.paneRect[k].z < 0.5f;
        // The windshield's curved ends can bend back farther than its bend (paneRect.w, kWindshieldBend 15 cm): on the DAF XF
        // 2021 its glass at the pillars lies 16-18 cm off the plane, 4-9 cm from its ends (probe_depth, 2026-11-04), and that
        // strip stayed dry. Glass with the outside behind it goes to the windshield within the panes' reach at its ends, down
        // to its bend over the outer kBendBand, as CoverReach does for covers. Not in the middle: the top of the Scania S's
        // instrument cover (a gap of more than kCoverGap behind it, under the cluster's hood) lies there 15-25 cm off the plane
        // and took the windshield's water for a day; a screen's cover keeps CoverReach.
        // (the windshield - slot 0 - as far as its ends were measured to leave its plane: EndReach)
        float reach = k == 0 ? EndReach() : K.paneInfo.z;
        float offPlane = K.paneRect[k].w;
        if (!flatPane && !cover) offPlane = lerp(reach, K.paneRect[k].w, saturate((K.paneRect[k].x - abs(PaneCoords(k, p).x)) / kBendBand));
        // A map the plugin learnt only ADDS glass to the windshield (K.paneDepth.w > 0): what the plane's own reach held before the
        // map stays its glass. A cell the views taught wrong, or one no view has shown, cut a strip the rule before had held - the
        // Mercedes Actros's right end in a headset, session v349 (1.6 % of the view's glass with no pane). Not under the game's own
        // depth textures: their panes hold their glass.
        bool learnt = byDepth && K.paneDepth.w > 0.0f;
        float dOld = abs(dPlane);
        bool oldOk = learnt && dOld < reach && dOld < offPlane;
        // (by the depth map the glass is told everywhere alike: within the map's grain of where it puts it, the ends as the middle)
        if (byDepth) reach = offPlane = byMap.y; // (a learnt map's unseen cells: the wider reach - WindshieldGlassMap)
        bool mapOk = d < reach && d < offPlane;
        float dUse = oldOk && !mapOk ? dOld : d;
        bool onFlatPlane = flatPane && dUse < kWindowFlat;
        float score = dUse + (InPaneRect(k, p) ? 0.0f : (onFlatPlane ? kOnPlane : 1.0f)) + (flatPane && !onFlatPlane ? kOffWindow : 0.0f);
        bool accepted = k < (int)(K.paneInfo.y + 0.5f) && (mapOk || oldOk) && (!cover || dUse < CoverReach(k, p)) &&
                        (K.paneRect[k].z > 0.5f || hitError < kHitReach) && OnPaneRect(k, p);
        // (on its plane within kOnPlane: a door glass that curves a little, or the camera's error, leaves it more than kWindowFlat off)
        if (accepted && flatPane && dUse < kOnPlane && dUse < flatBest) {
            flatBest = dUse;
            flatOwner = k;
        }
        if (accepted && flatPane && dUse < flatInsideD && InPaneRect(k, p)) {
            flatInsideD = dUse;
            flatInside = k;
        }
        if (accepted && score < bestScore) {
            bestScore = score;
            best = k;
            bestByLearntMap = learnt && mapOk && dUse == d;
            bestByGameMap = byDepth && !learnt && mapOk;
            bestD = dUse;
        }
    }
    // A door window's own glass is never the windshield's by the map the plugin learnt for it (2026-11-15): the cells no view has
    // shown are carried on along their row as the end bends (BuildWindshieldBend) and taken within kLearntUnseenReach, and where the
    // engine's windshield pane is wider than the cab - the Mercedes New Actros's, 2.85 m, its right end 33 cm past the door's plane -
    // that guess ran on past the pillar over the door glass, and a crescent of it at the door's front edge took the windshield's water,
    // its veil and its lip mapping once the views had taught the map ("um caminhão que está com uma falha no vidro", the user's report
    // of 2026-11-15 09:18; session e361: none just after the load, the crescent after the calibration's views). Glass that lies on a
    // window's own plane (within kOnPlane) and its rectangle is that window's; the game's own depth textures and the plane's reach
    // decide as before.
    if (best == 0 && bestByLearntMap && flatOwner > 0) best = flatOwner;
    // Nor by the game's OWN depth texture where the glass lies inside a flat window's own rectangle and nearer that window's plane than
    // to where the map puts the windshield's glass (2026-11-16): the ATS Ford Crown Victoria's door glass is curved, 1.5 to 2.7 cm off
    // its flat engine pane - the window's score carries kOffWindow for it - and a strip of it along the A-pillar, about 120 px wide,
    // lay within the map's reach of the windshield's bent end: GameGlass gave it pane 0, and it showed the windshield's water and
    // mapping, with steps (ar07; "no vidro esquerdo do motorista tinha um pedaço com o UV errado", the user). The windshield's own glass
    // lies on its map, within its grain (a centimetre) - nearer it than any window's plane but where the two cross. (`override
    // perfmask 65536`: the rule before, tests.)
    if (best == 0 && bestByGameMap && flatInside > 0 && flatInsideD < bestD && !PerfOff(65536u)) best = flatInside;
    // The windshield's glass past its plane's reach, where it runs on to the pane's own glass (above): glass no pane holds - or a
    // flat window holds off its own plane only (the windshield's end crossing a door's plane by the pillar: none holds it ON its
    // plane, flatOwner).
    linked = false;
    bool heldOffPlane = best > 0 && flatOwner < 0 && K.paneRect[max(best, 0)].z < 0.5f;
    [branch] if (link != 0 && !inOpening && (best < 0 || (link == 1 && heldOffPlane)) && (link == 1 || !cover) && LinkReach() > 0.0f &&
                 K.paneInfo.y > 0.5f && !(K.paneDepth.x > 0.0f)) {
        float2 q0 = PaneCoords(0, p);
        float d0 = dot(K.panePlane[0].xyz, p) - K.panePlane[0].w;
        bool mayBe = abs(q0.x) <= K.paneRect[0].x + kEndMargin && q0.y >= -kRectMargin && q0.y <= K.paneRect[0].y + kRectMargin + LinkTopRise(d0) &&
                     d0 >= -LinkReach() && d0 <= WindshieldOffPlane(q0);
        [branch] if (mayBe && link == 1) {
            // (glass with something right behind it - a cover, the black band over the pillar, a mirror's housing close by: the very
            // sheet only)
            float2 duvP = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f) * K.depthRect.xy + K.depthRect.zw;
            bool tight = cover || (K.depth.w > 0.5f && SceneViewDepth(g_depth.SampleLevel(g_point, duvP, 0)) - z < kLinkBehind);
            mayBe = WindshieldLinked(p, d0, ndc, tight);
        }
        if (mayBe) {
            best = 0;
            linked = true;
        }
    }
    return inOpening ? -1 : best;
}

int NearestPane(float2 ndc, float z, bool cover, int link) {
    bool inOpening, linked;
    return NearestPaneOr(ndc, z, cover, link, inOpening, linked);
}

// The glass of a window with something lying on its outside. The condensation is inside the glass: a wiper blade out there is
// veiled like the road. Two ways the game's glass loses a blade's pixels:
//  - The glass is there with the blade right behind it. NearestPane gives glass with an opaque surface right behind it to a
//    pane only within CoverReach of the pane's plane, which keeps a gauge's or a screen's cover out; a blade lying on glass
//    that leaves its pane's plane by more - the Peterbilt 389's windshield, two flat halves in a V under one fitted plane -
//    went the same way, and the blade's shape stayed clear in the veil: "a palheta passa por dentro da condensação ficando
//    totalmente visível" (the user, 2026-11-10; session 150a: the Fog view black on the blades, the GameGlass view no pane's).
//  - The glass is not there: the blade's model stands a hair in front of the glass's (the Freightliner Cascadia, session
//    150c: stretches of the blades with no game glass at all).
// What tells a window's glass from a cover's, and a blade from the cabin: the pane's own glass - the outside behind it, no
// cover - read a few centimetres away, and the depth it gives for this pixel. A cover is glass of its own, centimetres off
// that depth. Where the game's glass is missing, only something thin counts (ThinOnGlass): the post between the two halves
// of the 389's windshield stands almost in the glass's plane, and with any width allowed it took the veil (session 150d).
struct GlassAround {
    float4 near, nearZ; // +x, -x, +y, -y: the nearest reading of the pane's glass on each side - how far (m; 0: none), how deep
    float4 next, nextZ; // ... and the one after it
};

GlassAround ReadGlassAround(float2 uv, float z, int pane) {
    GlassAround a;
    a.near = a.nearZ = a.next = a.nextZ = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float px = K.screen.y / (2.0f * FovTan().y) / z; // pixels to a metre at that depth
    [loop] for (uint t = 0u; t < 12u; ++t) {
        uint side = t / 3u;
        float4 sel = float4(side == 0u ? 1.0f : 0.0f, side == 1u ? 1.0f : 0.0f, side == 2u ? 1.0f : 0.0f, side == 3u ? 1.0f : 0.0f);
        float dist = 0.04f * (float)(t % 3u + 1u);
        float2 dir = side < 2u ? float2(1.0f, 0.0f) : float2(0.0f, 1.0f);
        float2 uv2 = uv + dir * (((side & 1u) != 0u ? -dist : dist) * px) * K.screen.zw;
        if (any(uv2 < 0.0f) || any(uv2 > 1.0f)) continue;
        float2 duv2 = uv2 * K.depthRect.xy + K.depthRect.zw;
        float gy = g_glass.SampleLevel(g_point, duv2, 0).y;
        if (gy <= 0.0f) continue;
        float z2 = 1.0f / gy;
        if (z2 >= kMaxCabinGlass || CoverGlass(duv2, z2)) continue;
        if (NearestPane(float2(uv2.x * 2.0f - 1.0f, 1.0f - uv2.y * 2.0f), z2, false, 2) != pane) continue;
        if (dot(a.near, sel) <= 0.0f) {
            a.near += sel * dist;
            a.nearZ += sel * z2;
        } else if (dot(a.next, sel) <= 0.0f) {
            a.next += sel * dist;
            a.nextZ += sel * z2;
        }
    }
    return a;
}

// A point of the windshield (glass coordinates) near a blade or its arm this frame. What lies right outside the glass there is the
// wipers, which the condensation inside veils like the road (GlassRunsThrough, ThinOnGlass); anything else lying on the glass - the
// post between two halves of a windshield, a sensor's housing - stays clear of the veil: the user's picture of 2026-11-12, the veil
// over the Busscar Vissta's middle post, 3 cm wide on the screen like a blade, which the thin-on-glass test alone let through.
static const float kWiperNear = 0.05f; // m beside a blade's or an arm's line (a blade 3 cm wide, and the camera's error)
bool WiperPane() { return K.wipeBlade[0].z + K.wipeBlade[1].z + K.wipeBlade[2].z + K.wipeBlade[3].z > 0.5f; }
bool NearWiper(float2 g) {
    bool near = false;
    [unroll] for (uint w = 0u; w < 4u; ++w) {
        if (K.wipeBlade[w].z < 0.5f) continue;
        float4 sweep = g_wiperState[4u + w];
        float4 st = g_wiperState[w];
        float4 game = g_wiperState[9u + w];
        // Where the blade lies this frame, as an interval of the arm's angle: the sweep the water ran (from, to), the game's own blade, or
        // the tracked one, or parked. The blade drawn lies among them - a degree or so behind the game's, the sweep's end a frame's turn
        // ahead of it -: taken at the sweep's end alone, a moving blade at 1 m lay 3-6 cm off it and kept no veil, crossing the
        // condensation as if inside it (the user, 2026-11-12: "o movimento da palheta também passa por dentro da condensação").
        float a1 = sweep.w > 0.5f ? sweep.y : (st.z > 0.5f ? st.y : K.wipeArm[w].w);
        float d0 = sweep.w > 0.5f ? sweep.x - a1 : (st.z > 0.5f ? st.x - a1 : 0.0f);
        float dg = game.y > 0.5f ? game.x - a1 : 0.0f;
        d0 -= 6.2831853f * floor((d0 + 3.14159265f) / 6.2831853f);
        dg -= 6.2831853f * floor((dg + 3.14159265f) / 6.2831853f);
        float lo = min(0.0f, min(d0, dg)), hi = max(0.0f, max(d0, dg));
        float4 wp = K.wipePanto[w];
        // The blade: in the arm's space (common/arm_space.hlsli, a pantograph's too), within the interval and kWiperNear either side.
        float rad, ang;
        if (ArmPolar(g, K.wipeArm[w].xy, K.wipeArm[w].z, wp, rad, ang)) {
            float margin = kWiperNear / max(ArmSpeedRadius(wp, rad), 0.1f);
            float d = ang - a1;
            d -= 6.2831853f * floor((d + 3.14159265f) / 6.2831853f);
            near = near || (rad > K.wipeBlade[w].x - 0.03f && rad < K.wipeBlade[w].y + 0.03f && d >= lo - margin && d <= hi + margin);
        }
        // Its arm: from the pivot along the arm's angle to the blade (a pantograph's to the blade's middle), as wide as the interval there.
        float2 dir = float2(cos(a1), sin(a1)), side = float2(-dir.y, dir.x);
        float2 rel = g - K.wipeArm[w].xy;
        float along = dot(rel, dir), across = dot(rel, side);
        float armEnd = wp.x > 0.0f ? wp.x : K.wipeBlade[w].y;
        float swept = max(abs(lo), abs(hi)) * max(along, 0.0f);
        near = near || (along > -0.03f && along < armEnd + 0.03f && abs(across) < kWiperNear + swept);
    }
    return near;
}

// A point of the windshield (glass coordinates) on a wiper as the engine has it in this picture (K.engineBlade: each blade's two
// ends, the game's own numbers): within kBladeBeside of the blade's line - its rubber, frame and adapter - or of its arm's, from
// the arm's pivot to the blade's middle. No sweep and no camera's error to allow for: NearWiper took 5 cm either side of the arc
// swept in the frame, and the veil reached the cabin's things beside a blade (the user's picture of 2026-11-13).
static const float kBladeBeside = 0.03f; // m
static const float kArmBeside = 0.03f;   // m
float SegmentDistance(float2 q, float2 a, float2 b, float past) {
    float2 ab = b - a;
    float len = max(length(ab), 1e-4f);
    float t = clamp(dot(q - a, ab) / (len * len), -past / len, 1.0f + past / len);
    return length(q - (a + ab * t));
}
// How far (m) glass point q lies from the nearest wiper line of the engine's - a blade's, or its arm's from the pivot to the blade's
// middle (`arm`) - and that line's direction (`along`, unit, glass coordinates). 1e9: no wiper.
float EngineWiperBeside(float2 q, out float2 along, out bool arm) {
    float best = 1e9f;
    along = float2(1.0f, 0.0f);
    arm = false;
    uint n = (uint)(K.engineWipers.x + 0.5f);
    [unroll] for (uint w = 0u; w < 4u; ++w) {
        if (w >= n) continue;
        float2 a = K.engineBlade[w].xy, b = K.engineBlade[w].zw;
        float d = SegmentDistance(q, a, b, 0.03f);
        if (d < best) {
            best = d;
            along = b - a;
            arm = false;
        }
        if (K.wipeBlade[w].z > 0.5f) {
            float2 mid = 0.5f * (a + b);
            float da = SegmentDistance(q, K.wipeArm[w].xy, mid, 0.0f);
            if (da < best) {
                best = da;
                along = mid - K.wipeArm[w].xy;
                arm = true;
            }
        }
    }
    along /= max(length(along), 1e-4f);
    return best;
}
bool NearEngineWiper(float2 q) {
    float2 along;
    bool arm;
    return EngineWiperBeside(q, along, arm) < kBladeBeside;
}

// The cabin's things standing in front of the windshield's glass, told from a wiper that hides the game's glass. Both show no
// game glass, both are thin and at the glass's depth (ThinOnGlass), and the pane's depth texture cannot tell them either: its
// surface lies a centimetre or two off the glass's (session e308: the Scania Touring's microphone stem, which stands INSIDE the
// glass, read 0.5 to 1.7 cm beyond it, and kept its patch of veil with the blades parked and whenever one passed behind it - "só
// essa pequena falha", the user's picture of 2026-11-14). What tells them is that a wiper MOVES and the engine says where it is:
// what stands in front of the glass while no wiper is by is a thing of the cabin. The windshield's pass records it into the contact
// map (PSComposite: bit 8 away from every wiper's line, bit 16 by one), the tracker keeps it per texel of the glass (wiper.hlsl
// CSWiperTexels) and gives it back here: 1 a thing of the cabin stands there (never veiled), 2 none does - the glass was seen clear
// there, so what hides it now by a wiper's line is the wiper -, 0 not known: nothing seen there yet but by a wiper's line (what
// stands by a parked blade), or no map bound (a side view of a picture of several).
static const float kThingsHold = 0.08f; // m beside a wiper's line: nothing is learnt there while the wipers run (a blade's own frame and
                                        // adapter, the picture a step off the engine's blade: none of it may pass for a thing of the cabin)
uint CabinThingAt(float2 q) {
    float2 t = GlassToTex(q);
    if (any(t < 0.0f) || any(t > 1.0f)) return 0u;
    uint v = g_cabinThings.Load(int3(min(uint2(t * K.track.zw), uint2(K.track.zw) - 1u), 0));
    return (v & 8u) != 0u ? 1u : ((v & 16u) != 0u ? 2u : 0u);
}

// View depth of pane `pane`'s clean glass at a point of the picture - the outside behind it, no cover; 0: none there.
float PaneGlassAt(float2 uv2, int pane) {
    if (any(uv2 < 0.0f) || any(uv2 > 1.0f)) return 0.0f;
    float2 duv2 = uv2 * K.depthRect.xy + K.depthRect.zw;
    float gy = g_glass.SampleLevel(g_point, duv2, 0).y;
    if (gy <= 0.0f) return 0.0f;
    float z2 = 1.0f / gy;
    if (z2 >= kMaxCabinGlass || CoverGlass(duv2, z2)) return 0.0f;
    return NearestPane(float2(uv2.x * 2.0f - 1.0f, 1.0f - uv2.y * 2.0f), z2, false, 2) == pane ? z2 : 0.0f;
}

// No game glass at this pixel, inside the pane's rectangle: something stands in front of the glass. It lies on the glass - a
// wiper blade whose model stands a hair in front of the glass's - when it is thin and at the glass's depth: the pane's clean
// glass 2 or 4 cm away on both sides of it along one of four lines (across, up, the two diagonals: a blade 3 cm wide is
// crossed in at most 3.3 cm by the line nearest its width), no more than 6 cm apart, and this surface from 1.5 cm in front of
// the depth they give to 5 cm beyond it. Wider things stay out whatever their depth: the post between two halves of a
// windshield, a sensor's housing, a toll tag; the dashboard and the pillars have glass on one side only.
// `zPlane`: where the view ray meets the pane's plane (nothing farther than the pane's reach from it is looked at).
bool ThinOnGlass(float2 uv, float2 duv, float zPlane, int pane) {
    float sceneZ = SceneViewDepth(g_depth.SampleLevel(g_point, duv, 0));
    if (abs(sceneZ - zPlane) > 0.25f) return false;
    float px = K.screen.y / (2.0f * FovTan().y) / sceneZ; // pixels to a metre at that depth
    bool on = false;
    [loop] for (uint a = 0u; a < 4u && !on; ++a) {
        float2 dir = a == 0u ? float2(1.0f, 0.0f) : (a == 1u ? float2(0.0f, 1.0f) : (a == 2u ? float2(0.7071f, 0.7071f) : float2(0.7071f, -0.7071f)));
        float2 unit = dir * (0.02f * px) * K.screen.zw; // 2 cm along the line
        float zA = PaneGlassAt(uv + unit, pane), dA = 0.02f;
        if (zA <= 0.0f) {
            zA = PaneGlassAt(uv + 2.0f * unit, pane);
            dA = 0.04f;
        }
        if (zA <= 0.0f) continue;
        float zB = PaneGlassAt(uv - unit, pane), dB = 0.02f;
        if (zB <= 0.0f) {
            zB = PaneGlassAt(uv - 2.0f * unit, pane);
            dB = 0.04f;
        }
        if (zB <= 0.0f || dA + dB > 0.065f) continue;
        float lies = sceneZ - (zA * dB + zB * dA) / (dA + dB);
        on = lies > -0.015f && lies < 0.05f;
    }
    return on;
}

// Glass at view depth z with something right behind it: the pane's own where its glass around runs through here - two
// opposite sides meeting at this depth, or one side alone, read at two distances, leading here. The foot of a wiper arm
// stands at the glass's lower edge with the dashboard under it and, where that edge slopes, beside it too: with the two-sided
// test only, that foot stayed clear ("na parte de baixo do vidro ainda aparece a palheta", the user watching session 150b).
bool GlassRunsThrough(GlassAround a, float z) {
    bool across = a.near.x > 0.0f && a.near.y > 0.0f && abs((a.nearZ.x * a.near.y + a.nearZ.y * a.near.x) / (a.near.x + a.near.y) - z) < 0.03f;
    bool up = a.near.z > 0.0f && a.near.w > 0.0f && abs((a.nearZ.z * a.near.w + a.nearZ.w * a.near.z) / (a.near.z + a.near.w) - z) < 0.03f;
    // One side alone: its two readings carried on to here (the depth changes evenly along the glass over these distances).
    float4 led = a.nearZ - (a.nextZ - a.nearZ) * a.near / max(a.next - a.near, 1e-4f);
    float4 leads = float4(a.next.x > 0.0f ? 1.0f : 0.0f, a.next.y > 0.0f ? 1.0f : 0.0f, a.next.z > 0.0f ? 1.0f : 0.0f, a.next.w > 0.0f ? 1.0f : 0.0f);
    bool oneSide = any(leads * step(abs(led - z), float4(0.02f, 0.02f, 0.02f, 0.02f)) > 0.5f);
    return across || up || oneSide;
}

// Where this pixel's view ray meets this pane's plane: glass coordinates and the view depth of that point. Through the
// homography of the modelled camera, or through the game's own camera when it is known this frame.
float2 RayOnPane(float2 ndc, out float zGlass) {
    float3 X = float3(ndc, 1.0f);
    if (!gCorrect) {
        float hz = dot(K.homography2.xyz, X);
        zGlass = hz > 1e-6f ? K.homography2.w / hz : -1.0f; // -1: the plane is not in front
        return float2(dot(K.homography0.xyz, X), dot(K.homography1.xyz, X)) / max(hz, 1e-6f);
    }
    int k = (int)(K.paneInfo.x + 0.5f);
    float3 ray = float3(ndc.x * FovTan().x, ndc.y * FovTan().y, 1.0f);
    float3 eye = ToModel(float3(0.0f, 0.0f, 0.0f)), dir = ToModelDir(ray);
    float rn = dot(K.panePlane[k].xyz, dir);
    zGlass = abs(rn) > 1e-6f ? (K.panePlane[k].w - dot(K.panePlane[k].xyz, eye)) / rn : -1.0f; // ray depth = view depth (ray.z = 1)
    return PaneCoords(k, eye + dir * zGlass);
}

// Glass coordinates (m) per pixel along the screen's x and y: they size each pixel's footprint on the glass (the blur disc, the height
// map's mip, the taps) and carry the refraction from the glass to the screen (glassToPx). They must be those of the mapping the water is
// drawn with: where the pixel shows this pane's own glass (`own`), its glass's point projected onto the pane (gOwn), not where its view
// ray meets the pane's plane (gPlane). The two agree on glass that lies on the plane. Where the glass leaves it - the windshield's ends
// curving back to the pillars, 11 cm on the Volvo FH16 2012, a curved or tall mod windshield - the plane's hit runs ahead of the glass,
// and its derivatives were 1.4 to 2.6 times the drawn ones across the bend: drops there were drawn as soft, flat smears with too little
// refraction (the glass-shape investigation, 2026-11-09). The drawn mapping's derivatives come from pixels of the 2 x 2 quad, which may
// straddle a step of the glass - a mesh seam, the edge of a second layer, another pane's glass - and a centimetre's step read as a
// derivative is a huge footprint. So they are taken only where the pixels they come from (coarse derivatives, as the plane's: one pair
// of the quad's pixels along each axis, one Jacobian for the quad) all show this pane's glass, its depth changes across them no more
// than kQuadTilt allows and neither derivative exceeds the plane's by kQuadStretch; elsewhere the plane's, as before. The footprint is
// held to kFootprintMin .. kFootprintMax of the plane's, the Jacobian scaled with it. `px`: the pixel (SV_Position.xy).
// `state` (the Footprint debug view): 0 the plane's (not this pane's glass), 1 the drawn mapping's, 2 the drawn mapping's held at the
// clamp, 3 this pane's glass with the plane's (refused). `ratio`: the footprint drawn with (x) and the drawn mapping's before the clamp
// and the refusal (y), each over the plane's.
void MappingDerivatives(float2 gPlane, float2 gOwn, bool own, float glassZ, float2 px, out float2 dgdx, out float2 dgdy, out float state,
                        out float2 ratio) {
    dgdx = ddx(gPlane);
    dgdy = ddy(gPlane);
    float2 ox = ddx(gOwn), oy = ddy(gOwn);
    // The glass depth across the same pairs, against a surface tilted kQuadTilt from the screen's plane (view depth x the tangent of a
    // pixel's angle x the tilt). A pixel that is not this pane's glass stands for a depth far off, another one at each place of the quad:
    // a pair with any such pixel fails.
    uint2 q = (uint2)px & 1u;
    float zOwn = own ? glassZ : -1e4f * (1.0f + q.x + 2.0f * q.y);
    float zx = ddx(zOwn), zy = ddy(zOwn);
    float reach = 2.0f * kQuadTilt * glassZ;
    bool smooth = own && abs(zx) <= reach * FovTan().x * K.screen.z / PixelScale() && abs(zy) <= reach * FovTan().y * K.screen.w / PixelScale() &&
                  dot(ox, ox) <= kQuadStretch * kQuadStretch * dot(dgdx, dgdx) && dot(oy, oy) <= kQuadStretch * kQuadStretch * dot(dgdy, dgdy);
    float planeArea = max(abs(dgdx.x * dgdy.y - dgdy.x * dgdx.y), 1e-30f);
    float drawn = sqrt(abs(ox.x * oy.y - oy.x * ox.y) / planeArea);
    float held = clamp(drawn, kFootprintMin, kFootprintMax);
    ratio = float2(1.0f, drawn);
    state = own ? 3.0f : 0.0f;
    if (smooth && drawn > 0.0f) {
        dgdx = ox * (held / drawn);
        dgdy = oy * (held / drawn);
        ratio.x = held;
        state = held != drawn ? 2.0f : 1.0f;
    }
}

// (FromModel, FromModelDir: with ToModel, above)

// The view ray of this pixel on pane `pane` (WaterColor's PaneView): `ray` the pixel's view ray at depth 1.
PaneView ViewOnPane(int pane, float3 ray) {
    PaneView pv;
    float3 n = K.panePlane[pane].xyz;
    // (out of the cabin: away from the eye)
    if (dot(n, ToModel(float3(0.0f, 0.0f, 0.0f))) - K.panePlane[pane].w > 0.0f) n = -n;
    float3 rayM = ToModelDir(ray);
    float along = dot(rayM, n);
    // (a ray running along the pane - 3 deg and less from it - has no tangents worth the name: the tilt alone there)
    pv.on = !PerfOff(4096u) && along > 0.05f * length(rayM);
    pv.tangent = pv.on ? float2(dot(rayM, K.paneU[pane].xyz), dot(rayM, K.paneV[pane].xyz)) / along : float2(0.0f, 0.0f);
    pv.u = FromModelDir(K.paneU[pane].xyz);
    pv.v = FromModelDir(K.paneV[pane].xyz);
    pv.n = FromModelDir(n);
    return pv;
}

// A lip of pane `pane`'s glass (PSComposite: glass leaning toward the cabin up the pane): the glass coordinates this pixel shows -
// those of the point where its view ray meets the glass below the lip carried straight on. That glass is looked for down the pane
// on the screen, at up to kLipTaps places from 3 mm to 18 cm away (each read at its texel's centre, so that its point is exact): the
// first two neighbouring ones between which the glass leans by less than kLipBase. The surface through those two points and along the
// pane's width is the glass carried on; it passes through the lip's own foot, so the water runs on from the glass below with no
// step, whatever the windshield's curve from side to side. A pixel that is no lip lies on that surface itself and keeps its own
// point. `uv`: the pixel; `ray`: its view ray at depth 1; `glassZ`: its glass's view depth; `gOwn`: its own point's coordinates,
// returned when no such glass is found (the lip alone in the picture) or the surface found does not lie behind the pixel's glass.
static const float kLipLean = 0.30f;     // metres toward the cabin per metre up the pane: a lip from here ...
static const float kLipLeanBand = 0.10f; // ... to this much more
static const float kLipBase = 0.20f;     // the glass below a lip leans less than this
static const uint kLipTaps = 12u;
float2 LipGlass(int pane, float2 uv, float3 ray, float glassZ, float2 gOwn, out float how) {
    how = 0.0f; // the Lip debug view: 0 no glass found below, 1 the glass below carried on, 2 found and not behind this glass
    float3 nP = K.panePlane[pane].xyz, vP = K.paneV[pane].xyz;
    float3 eye = ToModel(float3(0.0f, 0.0f, 0.0f)), dir = ToModelDir(ray);
    float side = dot(nP, eye) - K.panePlane[pane].w < 0.0f ? -1.0f : 1.0f;
    float3 below = FromModel(eye + dir * glassZ - vP * 0.02f); // 2 cm down the pane from the pixel's glass
    if (below.z <= 1e-3f) return gOwn;
    float2 uvBelow = float2(below.x / (below.z * FovTan().x), below.y / (below.z * FovTan().y)) * float2(0.5f, -0.5f) + 0.5f;
    float2 down = (uvBelow - uv) * K.screen.xy;
    float len = length(down);
    if (len < 1e-3f) return gOwn;
    down /= len;                                              // down the pane, one pixel
    float pxPerM = K.screen.y / (2.0f * FovTan().y) / glassZ;   // pixels to a metre at that depth
    uint gw, gh;
    g_glass.GetDimensions(gw, gh);
    float2 dims = float2(gw, gh);
    float3 prev = float3(0.0f, 0.0f, 0.0f), a = prev, b = prev;
    float prevOff = 0.0f, prevV = 0.0f;
    bool hasPrev = false, found = false;
    [loop] for (uint t = 0u; t < kLipTaps && !found; ++t) {
        float ft = (float)t;
        float distPx = max((0.003f * (ft + 1.0f) + 0.0012f * ft * ft) * pxPerM, 2.0f * (ft + 1.0f));
        float2 uv2 = uv + down * distPx * K.screen.zw;
        if (any(uv2 < 0.0f) || any(uv2 > 1.0f)) break;
        float2 duv2 = (floor((uv2 * K.depthRect.xy + K.depthRect.zw) * dims) + 0.5f) / dims; // the texel's centre
        float gy = g_glass.SampleLevel(g_point, duv2, 0).y;
        float z2 = gy > 0.0f ? 1.0f / gy : 1e9f;
        if (z2 >= kMaxCabinGlass) {
            hasPrev = false; // a hole in the glass: two readings across it are no neighbours
            continue;
        }
        float2 uvC = (duv2 - K.depthRect.zw) / K.depthRect.xy;
        float3 p = eye + ToModelDir(float3((uvC.x * 2.0f - 1.0f) * FovTan().x, (1.0f - uvC.y * 2.0f) * FovTan().y, 1.0f)) * z2;
        float off = (dot(nP, p) - K.panePlane[pane].w) * side;
        float v = dot(vP, p);
        if (abs(off) > 0.25f) {
            hasPrev = false; // another window's glass
            continue;
        }
        if (hasPrev && prevV - v > 1e-4f && abs(prevOff - off) < kLipBase * (prevV - v)) {
            a = prev;
            b = p;
            found = true;
        }
        prev = p;
        prevOff = off;
        prevV = v;
        hasPrev = true;
    }
    if (!found) return gOwn;
    float3 m = cross(K.paneU[pane].xyz, a - b);
    float lm = length(m);
    if (lm < 1e-7f) return gOwn;
    m /= lm;
    float dn = dot(m, dir);
    if (abs(dn) < 1e-4f) return gOwn;
    float s = dot(m, a - eye) / dn; // the view depth where the ray meets the glass carried on
    how = 2.0f;
    if (s < glassZ - 0.001f || s > glassZ + 0.5f) return gOwn;
    how = 1.0f;
    return PaneCoords(pane, eye + dir * s);
}

// The windshield's water on the FLAT of its pane (K.perf.z, 2026-11-15; `override flatwater 0|1`): each of its pixels shows the water
// of the point where its view ray meets the pane's plane, not that of its glass's own point. So lie the game's own drops, and the
// water of another rain mod on a pane the game gives no depth map (the design notes) - the trucks' windshield panes,
// which the game makes wider than the glass for it (the Mercedes New Actros's 2.85 m). The glass's own points, taken off a glass
// model made of flat facets and set on the pane at right angles, broke the water into steps toward the pillars, squeezed it where the
// glass turns away, and past the rectangle it was borrowed (mirrored at the sides, squeezed at the top, carried up a lip): the
// user's "distorções nas bordas" (session e367, the GlassUV view on four trucks: steps and seams with the own point, one even grid to
// the glass's rim on the flat). The price: water that slides over glass off the plane as the head moves, and a blade seen off the
// line it wipes by the glass's distance from the plane times the view's slant (the Actros's far blade in e367's Contact view: 15 to
// 30 px of a 1920 px picture, the near blade none - not yet set right by where the blade is seen, as another rain mod does).
// Where: src/graphics/rain_system.cpp (the engine's own pane in one piece, no depth texture of the game's).
bool FlatWater() { return K.perf.z > 0.5f; }
// Where the game's rectangle ends before the glass does, the point lies past it: the top of the MAN TGX Euro 6's and the Scania
// Streamline's windshields went without water (session e368). Another rain mod measures how far its glass goes on and lays its
// water that far; here the main view's pass counts the windshield's own glass pixels by how far their point lies past the rectangle
// the water is simulated on (K.glass) - word 0 the pixels counted, then bins of kMarginBin past either side, past the top and past
// the bottom: src/simulation/glass_margins.h MarginCounts, the same layout - and that rectangle grows by the margins they ask for
// (the same on both sides, and at the top), while K.paneRect stays the engine's own for whose glass a point is.
static const uint kMarginSide = 24u, kMarginTop = 16u, kMarginBottom = 8u;
static const float kMarginBin = 0.025f;
// Below the rectangle's bottom (another rain mod finds up to 15 cm of glass there) the water of the band above the edge is carried
// down: the rectangle's bottom centre stays, and with it every pane coordinate.
static const float kFlatBottom = 0.15f;

// Windshield: whether something lies just outside the glass here - the wiper blades and arms - into the contact map (one
// pixel in four is plenty for its centimetre texels); the wiper tracker follows the game's blades from it. Texel i covers
// glass texture coordinates [i/N, (i+1)/N), as wiper.hlsl and the CPU read it back. Also runs under the full-screen
// GameGlass / Contact debug views, so the tracker keeps its input while they are shown.
// `paneOwn`: this pixel's game glass is this pass's pane's (PSComposite's own decision, NearestPane - told once a pixel).
void RecordContact(float4 pos, float2 uv, float2 ndc, bool paneOwn) {
    if (K.track.x < 0.5f || K.depth.w < 0.5f || K.view.z < 0.5f || !OnSampleGrid(pos.xy, 2u)) return;
    float zRay;
    float2 gRay = RayOnPane(ndc, zRay);
    if (zRay <= 0.0f) return;
    float2 duv = uv * K.depthRect.xy + K.depthRect.zw;
    float2 gi = g_glass.SampleLevel(g_point, duv, 0);
    if (gi.y <= 0.0f) return;
    float glassZ = 1.0f / gi.y;
    if (glassZ >= kMaxCabinGlass || (K.view.w > 0.5f && !paneOwn)) return;
    // On the glass's own point (as the pane's own glass carries its water, PSComposite's gOwn), not where the view ray meets the
    // pane's plane: the tracker then sees the blade where the water is drawn. At the curved end of the Volvo FH16's windshield the two
    // lie centimetres apart, and the blade drawn there was measured off the water it wipes (2026-11-13, sessions wb01-wb03;
    // sim::DrawnBladeMap). Glass measured by depth alone (view.w -1) keeps the ray's point. The composite reads the static contact
    // at the same point.
    // (the water on the flat of the pane - FlatWater - is drawn at the ray's point: learnt there as well)
    bool own = K.view.w > -0.5f && !((int)(K.paneInfo.x + 0.5f) == 0 && FlatWater());
    float2 t = GlassToTex(own ? PaneCoords((int)(K.paneInfo.x + 0.5f), ToModel(float3(ndc.x * FovTan().x, ndc.y * FovTan().y, 1.0f) * glassZ)) : gRay);
    if (any(t < 0.0f) || any(t > 1.0f)) return;
    float gap = SceneViewDepth(g_depth.SampleLevel(g_point, duv, 0)) - glassZ;
    // (performance, 2026-11-17: an OR only ever sets bits, and a few dozen pixels share each texel - the atomic only where a bit is
    // still missing; the texel ends with the same bits. The map is R32_UINT: a typed UAV load is allowed at feature level 11_0)
    const uint2 ci = min(uint2(t * K.track.zw), uint2(K.track.zw) - 1u);
    const uint bits = gap > -0.005f && gap < K.track.y ? 3u : 1u;
    [branch] if ((g_contact[ci] & bits) != bits) InterlockedOr(g_contact[ci], bits);
}

// Glass of the windshield BEYOND ITS OWN FRAME. A cab's model can leave a gap between the pillar's trim and the windshield's seal,
// and the windshield's glass - which runs on under the seal to the body - shows through it: a sliver of "glass" a few centimetres
// wide outside the opening, inside the pane's rectangle (the engine's own pane spans the cab's width) and on its plane. The Iveco
// Stralis has one by the left pillar's top, 2 x 4 cm; drops never showed there, the condensation's veil did ("esse cantinho no
// Stralis, tá detectando o q n devia", the user's picture of 2026-11-14). Told by what lies between it and the pane's middle: the
// seal the glass is bonded to - something that is no glass, at the glass's own depth. Looked for only near the pane's side ends
// (kFrameBand), from glass that ends within kFrameOut on its outer side (three reads tell the rest of the glass apart), pixel by
// pixel over kFrameIn toward the middle. A thing of the cabin in front of the glass (a mirror's foot, a screen on the pillar, a
// curtain) is nearer than the glass by more than kFrameDepth and cuts nothing off.
static const float kFrameBand = 0.30f;  // m from the pane's side ends
static const float kFrameOut = 0.03f;   // m
static const float kFrameIn = 0.035f;   // m
static const float kFrameDepth = 0.05f; // m of view depth
static const float kFrameSteps = 56.0f; // pixels marched at most
static const float kFrameNudge = 0.004f; // m
bool GlassOfCabinAt(float2 uv2, out float z2) {
    z2 = 0.0f;
    if (any(uv2 < 0.0f) || any(uv2 > 1.0f)) return false;
    float gy = g_glass.SampleLevel(g_point, uv2 * K.depthRect.xy + K.depthRect.zw, 0).y;
    if (gy <= 0.0f) return false;
    z2 = 1.0f / gy;
    return z2 < kMaxCabinGlass;
}
bool BeyondWindshieldFrame(float2 uv, float2 ndc, float glassZ) {
    if (K.depth.w < 0.5f || K.view.z < 0.5f || PerfOff(512u)) return false;
    float3 p = ToModel(float3(ndc.x * FovTan().x, ndc.y * FovTan().y, 1.0f) * glassZ);
    float2 q0 = PaneCoords(0, p);
    float qx = q0.x;
    if (K.paneRect[0].x - abs(qx) > kFrameBand) return false;
    // A centimetre toward the pane's middle, on the screen.
    float3 v = FromModel(p + K.paneU[0].xyz * (qx > 0.0f ? -0.01f : 0.01f));
    if (v.z <= 0.05f) return false;
    float2 cm = float2(0.5f + 0.5f * v.x / (v.z * FovTan().x), 0.5f - 0.5f * v.y / (v.z * FovTan().y)) - uv;
    float pxPerCm = length(cm * K.screen.xy);
    if (pxPerCm < 1.5f) return false; // (the glass seen edge-on: no telling)
    // The line looked along starts kFrameNudge nearer the pane's middle height than the pixel: along the glass's own top or bottom
    // edge - which runs the same way as the line - the pixels of the edge's row otherwise left and met the glass with the edge's
    // steps, and one row of them was cut all along it (session e303: 47 pixels of the Stralis's top edge beside its corner).
    float3 vn = FromModel(p + K.paneV[0].xyz * (q0.y > 0.5f * K.paneRect[0].y ? -kFrameNudge : kFrameNudge));
    if (vn.z > 0.05f) uv = float2(0.5f + 0.5f * vn.x / (vn.z * FovTan().x), 0.5f - 0.5f * vn.y / (vn.z * FovTan().y));
    float z2;
    bool inner = true;
    [unroll] for (int o = 1; o <= 3; ++o) inner = inner && GlassOfCabinAt(uv - cm * (kFrameOut * 100.0f / 3.0f * (float)o), z2);
    if (inner) return false; // glass on for kFrameOut outward: not at the glass's outer edge
    float2 px = cm / pxPerCm;
    float steps = min(kFrameIn * 100.0f * pxPerCm, kFrameSteps), zBefore = glassZ;
    [loop] for (float s = 1.0f; s <= steps; s += 1.0f) {
        float2 uv2 = uv + px * s;
        if (GlassOfCabinAt(uv2, z2)) {
            zBefore = z2;
            continue;
        }
        if (any(uv2 < 0.0f) || any(uv2 > 1.0f)) return false;
        // No glass: the seal at the glass's depth (this glass lies beyond it), or a thing in front of the glass (it does not).
        return abs(SceneViewDepth(g_depth.SampleLevel(g_point, uv2 * K.depthRect.xy + K.depthRect.zw, 0)) - zBefore) < kFrameDepth;
    }
    return false;
}

// A thing with no game glass in front of it, by a wiper's line, of which the map of the cabin's things knows nothing yet
// (CabinThingAt 0: it stands by a blade that has not moved since the cab was entered). A blade's or an arm's own runs ALONG the
// engine's line: kAlongStep and twice that along it, on one side at least, the picture shows no game glass either, and the surfaces
// there and here lie in one straight line (kAlongStraight of view depth). A thing of the cabin crossing the line does not: on both
// sides of it along the line the game's glass shows (the blade lies behind that glass - every official coach's and the Iveco
// Stralis's, session e308), or the blade does, farther from the eye than the thing. So the Scania Touring's microphone stem and the
// post under its steering wheel, which the parked blade's line crosses, take no veil before the first stroke either.
// `thingP`: the thing's point (model space), `thingZ` its view depth, `along` the line's direction in glass coordinates.
static const float kAlongStep = 0.025f;     // m
static const float kAlongStraight = 0.005f; // m
bool ThingBeside(float3 p, out float z) {
    z = 0.0f;
    float3 v = FromModel(p);
    if (v.z <= 0.05f) return false;
    float2 uv2 = float2(0.5f + 0.5f * v.x / (v.z * FovTan().x), 0.5f - 0.5f * v.y / (v.z * FovTan().y));
    float glassZ2;
    if (any(uv2 < 0.0f) || any(uv2 > 1.0f) || GlassOfCabinAt(uv2, glassZ2)) return false;
    z = SceneViewDepth(g_depth.SampleLevel(g_point, uv2 * K.depthRect.xy + K.depthRect.zw, 0));
    return true;
}
// A sliver of a door window's glass that its frame encloses. Where a window opens the game does not take all of its glass out of the
// opening: a strip of it a few millimetres wide stays stretched along the frame (the Scania Touring's driver window: 6 mm along the
// arch of its opening, the fixed glass on the arch's other side), and where that strip lay in what the pane keeps as fixed glass
// it took the condensation and the water - grey dashes inside the rubber, beside an opening with nothing in it ("Vai resolver
// isso?", the user's picture of 2026-11-14; session e309, the GameGlass and Fog views of the lowered window). Glass with no game
// glass kSliverReach to both sides of it along the pane's width, or along its height, is such a strip: the frame's rubber (at the
// glass's depth) or the opening (the outside) on either side. Not a thing of the cabin standing in front of the glass there - a
// mirror's screen, the wheel -: behind it the glass goes on. With the window closed the strip has the closed glass beside it and
// stays as wet and as misted as that glass. `p`: the glass's own point (model space).
static const float kSliverReach = 0.012f; // m
bool FrameOrOpeningAt(float3 p) {
    float3 v = FromModel(p);
    if (v.z <= 0.05f) return false; // (behind the eye: no telling)
    float2 uv2 = float2(0.5f + 0.5f * v.x / (v.z * FovTan().x), 0.5f - 0.5f * v.y / (v.z * FovTan().y));
    float glassZ2;
    if (any(uv2 < 0.0f) || any(uv2 > 1.0f) || GlassOfCabinAt(uv2, glassZ2)) return false; // (off the picture: no telling)
    return K.depth.w < 0.5f || SceneViewDepth(g_depth.SampleLevel(g_point, uv2 * K.depthRect.xy + K.depthRect.zw, 0)) > v.z - 0.06f;
}
bool GlassSliver(int pane, float3 p) {
    if (PerfOff(32768u)) return false;
    float3 du = K.paneU[pane].xyz * kSliverReach, dv = K.paneV[pane].xyz * kSliverReach;
    bool across = FrameOrOpeningAt(p + du);
    [branch] if (across) across = FrameOrOpeningAt(p - du);
    bool up = !across && FrameOrOpeningAt(p + dv);
    [branch] if (up) up = FrameOrOpeningAt(p - dv);
    return across || up;
}

// A thing standing AT the glass: the game's glass shows within 2 or 4 cm of this pixel on the screen (across, up or along a
// diagonal - the reach of ThinOnGlass) at this view depth, give or take kBesideDepth. Only such things are told to the map of the
// cabin's things (PSComposite): a steering wheel or a dashboard's top 30 cm inside the glass is no rival of a wiper, and taken
// straight down onto the pane it would mark glass that is in plain view - where a blade that hides the game's glass would then
// pass for a thing of the cabin and lose its veil.
static const float kBesideDepth = 0.06f; // m
bool GlassBeside(float2 uv, float z) {
    float px = K.screen.y / (2.0f * FovTan().y) / z; // pixels to a metre at that depth
    bool found = false;
    [loop] for (uint a = 0u; a < 16u && !found; ++a) {
        uint axis = (a >> 1) & 3u;
        float2 dir = axis == 0u ? float2(1.0f, 0.0f) : (axis == 1u ? float2(0.0f, 1.0f) : (axis == 2u ? float2(0.7071f, 0.7071f) : float2(0.7071f, -0.7071f)));
        float reach = ((a & 8u) != 0u ? 0.02f : 0.04f) * ((a & 1u) != 0u ? -1.0f : 1.0f);
        float z2;
        found = GlassOfCabinAt(uv + dir * (reach * px) * K.screen.zw, z2) && abs(z2 - z) < kBesideDepth;
    }
    return found;
}

bool RunsAlongWiper(int pane, float3 thingP, float thingZ, float2 along) {
    float3 d = (K.paneU[pane].xyz * along.x + K.paneV[pane].xyz * along.y) * kAlongStep;
    float a1, a2, b1, b2;
    bool onA = ThingBeside(thingP + d, a1), onB = ThingBeside(thingP - d, b1);
    bool straight = onA && onB && abs(thingZ - 0.5f * (a1 + b1)) < kAlongStraight;
    [branch] if (!straight && onA) straight = ThingBeside(thingP + 2.0f * d, a2) && abs(thingZ - (2.0f * a1 - a2)) < kAlongStraight;
    [branch] if (!straight && onB) straight = ThingBeside(thingP - 2.0f * d, b2) && abs(thingZ - (2.0f * b1 - b2)) < kAlongStraight;
    return straight;
}

// Game glass debug view over the whole screen: red = game glass, green = its view depth (0..3 m), blue = the pane it
// belongs to (brighter for later slots; none = 0). Cabin glass left without water for a reason shows without red: pure
// blue, a screen's or a gauge's cover (CoverGlass) that a pane would otherwise take; cyan, glass a pane takes only within
// the margin beyond its rectangle (its pass ends at the rectangle: the pane was measured too small there).
float4 GameGlassView(float2 uv, float2 ndc) {
    float2 duv = uv * K.depthRect.xy + K.depthRect.zw;
    float2 gi = K.view.z > 0.5f ? g_glass.SampleLevel(g_point, duv, 0) : float2(0.0f, 0.0f);
    if (gi.y <= 0.0f) return float4(0.0f, 0.0f, 0.0f, 1.0f);
    float z = 1.0f / gi.y;
    int pane = NearestPane(ndc, z, CoverGlass(duv, z), 1);
    if (z < kMaxCabinGlass) {
        if (pane < 0 && NearestPane(ndc, z, false, 0) >= 0) return float4(0.0f, 0.0f, 1.0f, 1.0f);
        if (pane >= 0 && !InPaneRect(pane, ToModel(float3(ndc.x * FovTan().x, ndc.y * FovTan().y, 1.0f) * z))) return float4(0.0f, 1.0f, 1.0f, 1.0f);
        // Window glass no pane holds - the outside behind it, nothing opaque within half a metre (a gauge's or a screen's cover has
        // its dial right behind): lime. It showed as the covers do (red, no blue), and the checks counted a bus's fixed glass by the
        // driver - a square metre without water - as "out of reach" beside the instrument covers (the Volvo 9700, the user's picture
        // of 2026-11-14; tools/gg_check.py now counts it apart and fails on it).
        if (pane < 0 && K.depth.w > 0.5f && SceneViewDepth(g_depth.SampleLevel(g_point, duv, 0)) - z > 0.5f) return float4(0.2f, 1.0f, 0.0f, 1.0f);
        // Glass of the windshield beyond its own frame, left without water on purpose (BeyondWindshieldFrame): dark teal.
        if (pane == 0 && BeyondWindshieldFrame(uv, ndc, z)) return float4(0.0f, 0.35f, 0.35f, 1.0f);
    }
    return float4(1.0f, saturate(z / kMaxCabinGlass), pane < 0 ? 0.0f : (pane + 1.0f) / max(K.paneInfo.y, 1.0f), 1.0f);
}

// Depth debug view over the whole screen, metric so that a screenshot can be read back: red = the scene depth, green =
// the game glass, each as view depth over kDepthViewRange (1: that far or farther, the sky; 0 in green: no glass), blue =
// half where the scene lies within kCoverGap behind the glass (a screen's or a gauge's cover, CoverGlass). The picture is
// an sRGB view: decode the channels to linear first.
static const float kDepthViewRange = 4.0f; // m
float4 DepthView(float2 uv) {
    float2 duv = uv * K.depthRect.xy + K.depthRect.zw;
    float scene = K.depth.w > 0.5f ? SceneViewDepth(g_depth.SampleLevel(g_point, duv, 0)) : 1e9f;
    float2 gi = K.view.z > 0.5f ? g_glass.SampleLevel(g_point, duv, 0) : float2(0.0f, 0.0f);
    bool cover = gi.y > 0.0f && scene - 1.0f / gi.y < kCoverGap;
    return float4(saturate(scene / kDepthViewRange), gi.y > 0.0f ? saturate(1.0f / gi.y / kDepthViewRange) : 0.0f, cover ? 0.5f : 0.0f, 1.0f);
}

// Contact debug view over the whole screen: what lies just outside the game's glass at each pixel - wiper blades and
// arms, the glass frame. Red to yellow: the visible surface lies 0..12 cm beyond the glass (along the view ray); green
// tint: farther; blue: in front of the glass (should not happen where the glass is visible); no glass: darkened scene.
// The engine's wiper blades drawn over the Contact view (K.debugWipers): the point this pixel shows - on the glass where the game's
// glass is, else whatever stands there (a blade hides the glass) - taken straight down onto the windshield's pane, as the engine
// takes its blades there. Green within 4 mm of a blade the sweep is fed with this frame, magenta of the blade the engine's memory
// holds at this pass, white of both: which of the engine's readings the picture's own blades are (2026-11-14 night).
// (One return at the end of each: with early returns, fxc took ContactView for a function that may return nothing, X4000.)
float3 BladeOverlay(float2 uv, float3 base, float viewZ) {
    uint n = (uint)(K.debugWipers.x + 0.5f);
    float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
    float3 p = ToModel(float3(ndc.x * FovTan().x, ndc.y * FovTan().y, 1.0f) * max(viewZ, 0.0f));
    bool near = n > 0u && viewZ > 0.0f && viewZ <= 6.0f && abs(dot(K.panePlane[0].xyz, p) - K.panePlane[0].w) <= 0.35f;
    float2 q = PaneCoords(0, p);
    float fed = 1e9f, hook = 1e9f;
    [unroll] for (uint w = 0u; w < 4u; ++w) {
        float use = w < n ? 0.0f : 1e9f;
        fed = min(fed, SegmentDistance(q, K.debugBladeFed[w].xy, K.debugBladeFed[w].zw, 0.0f) + use);
        hook = min(hook, SegmentDistance(q, K.debugBladeHook[w].xy, K.debugBladeHook[w].zw, 0.0f) + use);
    }
    bool onFed = near && fed < 0.004f, onHook = near && hook < 0.004f;
    return onFed && onHook ? float3(1.0f, 1.0f, 1.0f) : (onFed ? float3(0.0f, 1.0f, 0.2f) : (onHook ? float3(1.0f, 0.0f, 1.0f) : base));
}
float4 ContactView(float2 uv) {
    float2 duv = uv * K.depthRect.xy + K.depthRect.zw;
    float3 scene = g_scene.SampleLevel(g_point, uv, 0).rgb * 0.35f;
    float2 gi = K.view.z > 0.5f ? g_glass.SampleLevel(g_point, duv, 0) : float2(0.0f, 0.0f);
    float sceneZ = K.depth.w > 0.5f ? SceneViewDepth(g_depth.SampleLevel(g_point, duv, 0)) : 0.0f;
    bool onGlass = gi.y > 0.0f && K.depth.w >= 0.5f;
    float overlayZ = gi.y > 0.0f ? 1.0f / max(gi.y, 1e-6f) : sceneZ;
    float gap = sceneZ - overlayZ;
    float3 c = gap < -0.005f ? float3(0.1f, 0.2f, 1.0f) : (gap < 0.12f ? float3(1.0f, saturate(gap / 0.12f), 0.0f) : float3(scene.r, scene.g + 0.25f, scene.b));
    return float4(BladeOverlay(uv, onGlass ? c : scene, overlayZ), 1.0f);
}

// The composite, specialised at compile time: kSidePane - a pane no blade sweeps (a door window, the roof, a salon...): no wiper, no
// blade contact, no lip -, kDebugViews - the debug views compiled in (shaders/composite_side.hlsl, composite_play.hlsl,
// composite_side_play.hlsl define them and include this file). The pass picks the variant (RainSystem::Impl::Composite): one shader
// with every part in it took 101 temporary registers and some 23 700 instruction slots, and a pane's pass paid for all of it on every
// pixel whatever ran - a glass filling the picture cost 2.3 ms at 1080p (session sd08; the user, 2026-11-13: "reduz a GPU").
#ifndef RR_COMPOSITE_SIDE
#define RR_COMPOSITE_SIDE 0
#endif
#ifndef RR_COMPOSITE_DEBUG
#define RR_COMPOSITE_DEBUG 1
#endif
#ifndef RR_COMPOSITE_LOOK
#define RR_COMPOSITE_LOOK 0 // (1: the water's look after the user's reference - composite_look.hlsl, composite_look_side.hlsl)
                             // (2: the reference water itself, its own maps and material - composite_fx.hlsl, composite_fx_side.hlsl)
#endif
static const bool kSidePane = RR_COMPOSITE_SIDE != 0;  // (composite_side.hlsl, composite_side_play.hlsl)
static const bool kDebugViews = RR_COMPOSITE_DEBUG != 0; // (composite_play.hlsl, composite_side_play.hlsl: 0)
// ------------------------------------------------------------------ the water's look after the reference look (RR_COMPOSITE_LOOK)
// The user's reference for how rain on a windscreen should look (2026-11-15; the design notes and the study
// notes of the sessions). Rebuilt here from that study, in our own code: every
// water of the pane is ONE surface with ONE material, where the look until then drew drops, film, mist and trails each its own way
// ("é como se a chuva fossem camadas separadas", the user).
//  - The surface is a height of 0..1, not millimetres: a drop is a mesa - flat over the inner seven tenths of its radius, falling
//    from there to its contact line (LookMesa) -, a trail or film is a plateau of its own, and the two combine by the greater.
//  - Its slope is taken from a smoothed level of that height (a couple of millimetres), so bodies that overlap join without a
//    crease, while the outline is read crisp.
//  - A drop's flat middle shows the scene where it is; its rim bends the view by a share of the PICTURE's size for a unit of the
//    normal (no distance, no index of refraction: a small wide-angle lens), read as blurred as the bend changes across the pixel;
//    and mirrors the outside in the direction the rim faces, more the steeper it is (a Fresnel term by the tilt).
//  - A film or trail shows a small share of its slope. Where water stands close over a hand's width the view behind goes soft
//    (the thick-water layer), up to six tenths.
// Fitted to our glass and our simulation, where the reference's own numbers failed on the bench (2026-11-15):
//  - its widths are a few of ITS pixels on a car's windscreen seen from 0.6 m; a truck's driver sits twice as far from the glass,
//    so the slope is read in pixels of OUR picture (LookWater);
//  - what the picture cannot resolve as a lens - a drop narrower than those reads, the droplets a running drop left, the rain's
//    mist - shows what such a lens shows on the whole, the outside around it far and wide (common/look_water.hlsli LookLensless):
//    by the slope alone those drops could not be seen at all;
//  - the simulation's trail is the droplets a running drop left, and dozens of drops run at a time: drawn as the reference's
//    plateau of water every one of them was a stripe of displaced scene - a bar code. They are drawn as the droplets they are;
//    only the widest fresh trails show as a plateau;
//  - the sheet a hard impact leaves is thin water: a low mesa (LookThin), not a drop's.
// Not here yet: the sun's glint and the lights' (no sun direction from the game), the wipers' smudge and traces (the lines and
// lace of the look until now are not drawn either), the heavy-rain scalar's memory, the rain's film (the reference has no such
// layer) - the design notes 5.0, stages N2 to N5.
struct LookNumbers {
    float refrLight;   //  0 the bend per unit of normal, in shares of the picture (light rain)            0.25
    float refrHeavy;   //  1 ... in the heaviest rain                                                     0.5
    float slopeGain;   //  2 the normal per unit of the height's change across 2 x stepMm                 2.2
    float filmNormal;  //  3 the share of its slope a film or trail shows (a drop: all of it)             0.04
    float fresnelBase; //  4 the mirror's share on a flat drop that lies on dry glass                     0.2
    float fresnelTilt; //  5 ... plus this times (1 - nz)^3                                               0.5
    float reflGain;    //  6 the mirrored light's gain                                                    1
    float transmit;    //  7 what the water lets through                                                  0.95
    float outline;     //  8 where our contact line lies on the reference's drop, in its splat radii      0.7
    float blurGain;    //  9 the thick-water blur's gain (the reference shows no blur: off)               0
    float smoothMm;    // 10 the least width the slope's level is smoothed over (mm)                      1.9
    float stepMm;      // 11 the least half distance the slope is taken across (mm)                       0.7
    float trailGain;   // 12 a trail's plateau per mm of the droplets the field holds there               0.6
    float fogGain;     // 13 the heavy-rain scalar per unit of mean water cover                           1.2
    float rain;        // 14 the rain, 0..1 (the pane's own unless a test gives it)
    float smoothPx;    // 15 ... that width in pixels of the picture, where it is more                    2.8
    float stepPx;      // 16 ... that half distance in pixels, where it is more                           1
    float thin;        // 17 what thin water (an impact's sheet) keeps of a mesa's height                 0.45
    float lensless;    // 18 how much the water without a lens of its own shows, 0..1                     1
    float spark;       // 19 the sparks a resolved drop's rim takes from the lights' map (gain)           0.3
    float sparkSmall;  // 20 ... and a drop the picture cannot resolve, a droplet (gain)                  0.6
    float relief;      // 21 thick water's ripples: the fold they make, pixels of picture a pixel (0: no ripples) 1.5
    float sparkReach;  // 22 the width of lights a small drop gathers, in picture heights                 0.1
    float rimDark;     // 23 the cabin's dark a steep rim shows by night (0: none)                        0.8
    float lensRing;    // 24 ... and a drop without a lens of its own (0: none)                           0.45
    float reliefLen;   // 25 the ripples' spacing, times the film relief's own                            2
    float craterDepth; // 26 the rain's craters in thick water, times the film relief's own               0.5
    float sparkTone;   // 27 1: sparks over the opacity, their colour kept; 0: the first build's way      1
    float lampGate;    // 28 1: only small bright things are lamps, a clipped core takes its halo's hue   1
    float mistSpark;   // 29 the share of the small drops' sparks the mist takes                          0.25
    float mirrorEdge;  // 30 the mirror past the picture's edge shows the outside's mean light (0: the edge) 1
    float wipeGate;    // 31 no thick water right behind a blade (0: as anywhere)                         1
};
float LookNumber(float given, float builtIn) { return given >= 0.0f ? given : builtIn; }
LookNumbers LookLoad() {
    LookNumbers n;
    n.refrLight = LookNumber(K.look.y, 0.25f);
    n.refrHeavy = LookNumber(K.look.z, 0.5f);
    n.slopeGain = LookNumber(K.look.w, 2.2f);
    n.filmNormal = LookNumber(K.lookA.x, 0.04f);
    n.fresnelBase = LookNumber(K.lookA.y, 0.2f);
    n.fresnelTilt = LookNumber(K.lookA.z, 0.5f);
    n.reflGain = LookNumber(K.lookA.w, 1.0f);
    n.transmit = LookNumber(K.lookB.x, 0.95f);
    n.outline = clamp(LookNumber(K.lookB.y, 0.7f), 0.5f, 1.0f);
    n.blurGain = LookNumber(K.lookB.z, 0.0f);
    n.smoothMm = LookNumber(K.lookB.w, 1.9f);
    n.stepMm = LookNumber(K.lookC.x, 0.7f);
    n.trailGain = LookNumber(K.lookC.y, 0.6f);
    n.fogGain = LookNumber(K.lookC.z, 1.2f);
    n.rain = saturate(K.lookC.w);
    n.smoothPx = LookNumber(K.lookD.x, 2.8f);
    n.stepPx = LookNumber(K.lookD.y, 1.0f);
    n.thin = saturate(LookNumber(K.lookD.z, 0.45f));
    n.lensless = saturate(LookNumber(K.lookD.w, 1.0f));
    n.spark = LookNumber(K.lookE.x, 0.3f);
    n.sparkSmall = LookNumber(K.lookE.y, 0.6f);
    n.relief = LookNumber(K.lookE.z, 1.5f);
    n.sparkReach = clamp(LookNumber(K.lookE.w, 0.1f), 0.02f, 1.0f);
    n.rimDark = saturate(LookNumber(K.lookF.x, 0.8f));
    n.lensRing = saturate(LookNumber(K.lookF.y, 0.45f));
    n.reliefLen = LookNumber(K.lookF.z, 2.0f);
    n.craterDepth = LookNumber(K.lookF.w, 0.5f);
    n.sparkTone = LookNumber(K.lookG.x, 1.0f);
    n.lampGate = LookNumber(K.lookG.y, 1.0f);
    n.mistSpark = saturate(LookNumber(K.lookG.z, 0.25f));
    n.mirrorEdge = saturate(LookNumber(K.lookG.w, 1.0f));
    n.wipeGate = saturate(LookNumber(K.lookH.x, 1.0f));
    return n;
}
// The mesa of a height-map texel (x the water's height in mm, y its cover, w how deep into its body: 1 at a drop's middle, 0 at
// its contact line): common/look_water.hlsli LookMesaHeight, less for thin water (LookThin, by the water's depth where it lies).
float LookMesa(float4 texel, LookNumbers L) {
    return LookMesaHeight(texel.w, texel.y, L.outline) * LookThin(texel.x / max(saturate(texel.y), 1e-3f), L.thin);
}
// The micro droplets: how much of the pixel one covers (0..1). Cells of kMicroCell on the glass, at most one droplet each,
// `density` of them filled (the places and sizes of the look until now: MicroDroplets).
float LookMicro(float2 g, float footprint, float density) {
    float2 cellF = g / kMicroCell;
    int2 cell0 = (int2)floor(cellF);
    float best = 0.0f;
    [unroll] for (int dy = -1; dy <= 1; ++dy)
        [unroll] for (int dx = -1; dx <= 1; ++dx) {
            int2 c = cell0 + int2(dx, dy);
            uint h = rr_hash2((uint)c.x * 73856093u, (uint)c.y * 19349663u);
            if (rr_unorm(h) >= density) continue;
            uint h2 = rr_hash(h), h3 = rr_hash(h2), h4 = rr_hash(h3);
            float r = lerp(kMicroRMin, kMicroRMax, rr_unorm(h4) * rr_unorm(h4));
            float2 rel = g - (float2(c) + 0.2f + 0.6f * float2(rr_unorm(h2), rr_unorm(h3))) * kMicroCell;
            float aa = max(footprint, 1e-5f);
            best = max(best, saturate((r - length(rel)) / aa + 0.5f) * saturate(r / aa));
        }
    return best;
}
// The outside mirrored by water whose normal is the pane's, tilted by `tilt` (its x along the pane's width, y up it) and standing
// `nz` along the pane's own normal: the scene, smoothed, in the direction 0.3 x the mirrored view + 0.7 x that normal - mostly where
// the water faces, as the reference takes its sky. (No sky map of the game's: the picture itself, held at its edge past it.)
// `toAmbient`: how much a direction that lands past the picture shows the outside's mean light instead of the picture's edge (on a
// door window nearly every mirrored direction is sideways, and every drop mirrored one edge column: LookMirrorOffPicture).
float3 LookMirror(int pane, float2 tilt, float nz, float3 ray, float toAmbient) {
    float3 nP = K.panePlane[pane].xyz;
    if (dot(nP, ray) < 0.0f) nP = -nP; // outward: away from the eye
    float3 n = normalize(nP * nz + K.paneU[pane].xyz * tilt.x + K.paneV[pane].xyz * tilt.y);
    float3 d = normalize(0.3f * reflect(normalize(ray), n) + 0.7f * n);
    float dz = max(d.z, 0.08f);
    float2 at = float2(0.5f + 0.5f * d.x / (dz * FovTan().x), 0.5f - 0.5f * d.y / (dz * FovTan().y));
    float3 m = SampleSceneSmooth(clamp(at, 0.02f, 0.98f), 5.0f);
    float3 ambient = K.fogAmbient.w > 0.5f ? K.fogAmbient.rgb : m;
    return lerp(m, ambient, toAmbient * LookMirrorOffPicture(at.x, at.y));
}
// What the frame gives the look besides the pixel's own (set by PSComposite before LookWater): the cabin's dark and how much it is
// night (LookDusk of the outside's mean light), and how far the water has joined again since a blade passed (1: no blade here).
static float3 gLookCabin = float3(0.0f, 0.0f, 0.0f);
static float gLookDusk = 0.0f;
static float gLookJoined = 1.0f;
// The pixel's colour with this pane's water over `base` (the scene there). g: the pixel's glass point (m). From the field: `trail`,
// what the running drops left where they passed (its droplets channel: it fades, and the blades take it), and its change over the
// glass (per m); `micro`, the micro droplets' cover; `leftCover`, the share of the pixel under a droplet a running drop left
// (LeftDroplet). dgdx, dgdy: the glass (m) a step of one pixel across and down the picture spans; `footprint`: the width of the
// glass a pixel spans (m).
// (The rain's film - the field's water in micrometres - is not drawn by this look: the reference has no such layer.)
static const float2 kLookPoints[4] = {float2(0.125f, 0.375f), float2(-0.375f, 0.125f), float2(-0.125f, -0.375f), float2(0.375f, -0.125f)};
float3 LookWater(float2 g, float2 uv, float2x2 glassToPx, float footprint, float2 dgdx, float2 dgdy, int pane, float3 ray, float trail,
                 float2 trailPerM, float micro, float leftCover, float3 base) {
    LookNumbers L = LookLoad();
    float texel = K.optics3.y, top = K.optics3.z - 1.0f;
    // The slope's reads. The reference takes them 2.8 of its water map's texels wide and a texel to each side, and that map has a
    // texel a pixel of its picture: a lens whose rim is a few pixels wide. By the millimetre that is 1.9 and 0.7 on a car's
    // windscreen seen from 0.6 m - and a truck's driver sits twice as far from the glass: at those widths a drop's rim was ONE pixel
    // and the drop read as a ring, a small one as nothing (bench, 2026-11-15). So: in pixels of our picture, and no less than that
    // in millimetres (a 4K picture, a camera close to the glass).
    float stepM = max(1e-3f * L.stepMm, L.stepPx * footprint);
    float smoothM = max(1e-3f * L.smoothMm, L.smoothPx * footprint);
    float lodSmooth = clamp(log2(max(smoothM / texel, 1.0f)), 0.0f, top);
    float2 t = GlassToTex(g);
    float2 du = float2(stepM / K.glass.x, 0.0f), dv = float2(0.0f, stepM / K.glass.y);
    float wC = LookMesa(g_height.SampleLevel(g_linear, t, lodSmooth), L);                    // the mesas, smoothed, at the point ...
    float wX1 = LookMesa(g_height.SampleLevel(g_linear, t + du, lodSmooth), L), wX0 = LookMesa(g_height.SampleLevel(g_linear, t - du, lodSmooth), L);
    float wY1 = LookMesa(g_height.SampleLevel(g_linear, t - dv, lodSmooth), L), wY0 = LookMesa(g_height.SampleLevel(g_linear, t + dv, lodSmooth), L);
    float wAround = LookMesa(g_height.SampleLevel(g_linear, t, min(lodSmooth + 1.0f, top)), L); // ... and over twice that width
    float4 wide = g_height.SampleLevel(g_linear, t, clamp(log2(max(0.10f / texel, 1.0f)), 0.0f, top)); // the water over a hand's width
    // The trail: a plateau of its own where a wide drop has just run (under a drop there is always the drop's own).
    float zFilm = LookTrail(trail, L.trailGain);
    float2 zStep = trailPerM * (stepM * L.trailGain); // its change over stepM
    // The pixel's own water: four points of the height map within the pixel, each a quarter of it - the mesa there, how much of a
    // drop's body and of water it is, what shows of it (LookShown), and how much of that is a drop too narrow for the slope's reads
    // (the drop's radius, mm: the map's z over its cover) - and their means.
    float lodCrisp = clamp(log2(max(0.5f * footprint / texel, 1.0f)), 0.0f, top);
    float resolveMm = 500.0f * smoothM; // (half the width the slope's level is smoothed over)
    float w = 0.0f, body = 0.0f, amount = 0.0f, shown = 0.0f, unresolved = 0.0f;
    [unroll] for (int k = 0; k < 4; ++k) {
        float4 hk = g_height.SampleLevel(g_linear, GlassToTex(g + kLookPoints[k].x * dgdx + kLookPoints[k].y * dgdy), lodCrisp);
        float wk = LookMesa(hk, L);
        float bk = LookBody(wk, L.rain);
        float ak = max(max(zFilm, wk), bk);
        float sk = LookShown(ak);
        w += 0.25f * wk;
        body += 0.25f * bk;
        amount += 0.25f * ak;
        shown += 0.25f * sk;
        unresolved += 0.25f * sk * bk * LookUnresolved(hk.z / max(saturate(hk.y), 1e-3f), resolveMm);
    }
    unresolved *= L.lensless;
    float z = max(zFilm, w);
    // The surface is the greater of the two, and its change across 2 x stepM gives the normal's tilt (x along the pane, y up it).
    float hC = max(zFilm, wC);
    float hX1 = max(saturate(zFilm + zStep.x), wX1), hX0 = max(saturate(zFilm - zStep.x), wX0);
    float hY1 = max(saturate(zFilm + zStep.y), wY1), hY0 = max(saturate(zFilm - zStep.y), wY0);
    float2 slope = clamp(-L.slopeGain * float2(hX1 - hX0, hY1 - hY0), -1.0f, 1.0f);
    // The heavy-rain scalar (the water's mean cover around, thin water counting less).
    // (none right behind a blade: it comes back as the glass fills - gLookJoined, LookWipeGate)
    float heavy = LookHeavy(wide.y, wide.x, L.fogGain, L.thin) * LookHeavyRain(L.rain) * LookWipeGate(gLookJoined, L.wipeGate);
    // The micro droplets: where the glass around is dry, and everywhere under a heavy sheet. With the droplets the running drops
    // left, the water of the pixel that is far smaller than it; and all the water that shows in the pixel.
    float microDensity = LookMicroDensity(micro, zFilm, wAround, z, heavy);
    float microCover = 0.0f;
    [branch] if (microDensity > 0.01f) microCover = LookMicro(g, footprint, saturate(microDensity));
    float small = L.lensless * LookSmall(leftCover, microCover, amount);
    float shownAll = LookShownAll(shown, small);
    float cover = LookCover(saturate(leftCover + microCover), amount);
    // The normal: a film's slope counts a small share, a drop's in full.
    float strength = LookSlopeShare(body, L.filmNormal);
    float2 tilt = strength * slope;
    // Thick water is rippled water, not a blur: in the reference the unswept corner in heavy rain bends the lights into wavy
    // bands and the scene inside each band stays sharp. Where the heavy-rain scalar is up, the surface takes the ripples and the
    // rain's craters of a film that deep (common/film_relief.hlsli, stage A1's relief) - less under a drop's own body. Its gain
    // is set by the fold it makes in the picture (LookReliefGain), and where it folds past a pixel the read goes that much softer.
    float scale = lerp(L.refrLight, L.refrHeavy, L.rain); // the bend: a share of the picture for a unit of the normal
    float screenPx = max(K.screen.x, K.screen.y), mmPerPx = 1000.0f * footprint, reliefFold = 0.0f;
    [branch] if (heavy * L.relief > 0.004f) {
        float4 reliefJac;
        float reliefCurv;
        float2 relief = FilmReliefFull(1000.0f * g, K.film2.xy, K.film.z, K.proj.w, K.film.y * K.film3.w, 40.0f + 160.0f * heavy, 1.0f,
                                       float3(K.film.w, K.film2.z * L.reliefLen, K.film2.w * L.craterDepth), K.film4.xyz, reliefJac, reliefCurv);
        float reliefGain = LookReliefGain(L.relief, mmPerPx, scale, screenPx) * heavy * (1.0f - 0.7f * body);
        tilt += relief * reliefGain;
        reliefFold = LookReliefFold(reliefCurv, reliefGain, mmPerPx, scale, screenPx);
    }
    float tiltLen = min(length(tilt), 0.999f);
    float nz = sqrt(1.0f - tiltLen * tiltLen);
    // The bend: against the tilt on the screen.
    float2 dirPx = mul(glassToPx, tilt);
    float dirLen = length(dirPx);
    float2 bendUv = dirLen > 1e-9f ? -(dirPx / dirLen) * (tiltLen * scale) : float2(0.0f, 0.0f);
    bendUv *= ParallaxScale(uv, bendUv); // (what stands right behind the glass - a blade, a mirror's foot - barely moves)
    // How fast the bend changes across the pixel sets how blurred the scene is read (the reference leaves that to the sampler's
    // own level of the bent coordinates): the tilt's change over the glass, from the same five reads.
    float2 bendRate = L.slopeGain * strength * 2.0f * abs(float2(hX1 + hX0 - 2.0f * hC, hY1 + hY0 - 2.0f * hC)) / stepM; // per metre
    float folded = scale * screenPx * max(bendRate.x, bendRate.y) * footprint;
    float lodBend = log2(1.0f + folded + max(reliefFold - 1.0f, 0.0f)) + LookBlurBiasRelief(heavy, w, L.relief > 0.0f ? 1.0f : 0.0f);
    float3 through = SceneAtLevel(clamp(uv + bendUv, 0.0015f, 0.9985f), max(clamp(lodBend, 0.0f, 9.0f), gFogLod)) * L.transmit;
    through *= LookSteepDim(nz); // (steeper than the picture can answer for: dimmer, as the reference's sky)
    // By night and in a tunnel a steep rim shows the cabin's dark: a dark bead against a lit wall (LookRimDark).
    through = lerp(through, gLookCabin, LookRimDark(nz, gLookDusk, L.rimDark));
    // The mirror, by the tilt: none on a flat film, up to half on a steep rim; a flat drop on dry glass keeps a fifth.
    float onTrail = LookOnTrail(w, z);
    float mirror = LookMirrorShare(nz, onTrail, L.fresnelBase, L.fresnelTilt);
    float3 water = through;
    [branch] if (mirror > 0.004f) water = lerp(through, LookMirror(pane, tilt, nz, ray, L.mirrorEdge) * L.reflGain, mirror);
    // The water whose lens the picture cannot resolve. A drop narrower than the slope's reads shows what such a lens shows on the
    // whole: the outside around it, far and wide (an eighth of the picture's height a texel of that level). The droplets - the
    // rain's mist, a running drop's - show the scene right behind them, softened and a little darker (LookSmallShare: why).
    float wideShare = LookUnresolvedShare(unresolved, shownAll), smallShare = LookSmallShare(small, shown, shownAll);
    [branch] if (wideShare > 0.004f) {
        float3 lens = SceneAtLevel(uv, max(log2(max(K.screen.y, 16.0f)) - 3.0f, gFogLod)) * (L.transmit * kLookWideDim);
        lens = lerp(lens, gLookCabin, LookLensRing(gLookDusk, L.lensRing)); // (by night such a drop is mostly the cabin's dark)
        water = lerp(water, lens, wideShare);
    }
    [branch] if (smallShare > 0.004f) {
        float3 droplet = SceneAtLevel(uv, max(kLookSmallLod, gFogLod)) * (L.transmit * kLookSmallDim);
        droplet = lerp(droplet, gLookCabin, LookSmallDark(gLookDusk) * L.lensRing / 0.45f); // (its dark rim: seen against any background)
        water = lerp(water, droplet, smallShare);
    }
    // The answer to the lights (common/look_water.hlsli LookLampBoost): what the water gathers of the lights' map. A resolved rim
    // gathers the patch its bend sweeps (the level the bend asks for; the map is half the picture's size, a level less); a drop
    // without a lens of its own gathers the lamps around it, as wide as such a lens sees, the mist a share of that. Added AFTER the
    // water's own opacity and scaled to keep the lamp's colour (LookSparkToneScale): a spark is light on top, not part of the view.
    float3 sparks = float3(0.0f, 0.0f, 0.0f);
    {
        uint lw, lh, lightLevels;
        g_lights.GetDimensions(0, lw, lh, lightLevels);
        [branch] if (lw > 1u && shownAll > 0.004f) {
            float topLight = (float)lightLevels - 1.0f;
            float resolvedShare = saturate(1.0f - wideShare - smallShare);
            float rimShare = L.spark * LookSparkShare(tiltLen) * resolvedShare;
            [branch] if (rimShare > 0.004f)
                sparks += rimShare * LightsTap(clamp(uv + bendUv, 0.0015f, 0.9985f), clamp(lodBend - 1.0f, 0.0f, topLight));
            float smallSparks = L.sparkSmall * LookSmallSparkShare(wideShare, smallShare, L.mistSpark);
            [branch] if (smallSparks > 0.004f)
                sparks += smallSparks * LightsTap(uv, clamp(log2(max(L.sparkReach * K.screen.y, 2.0f)) - 1.0f, 0.0f, topLight));
        }
    }
    if (L.sparkTone < 0.5f) water += sparks; // (tests: the first build's way - inside the opacity, clipping channel by channel)
    float alpha = LookAlpha(onTrail, mirror, shownAll);
    // The thick-water blur of the first builds (off: the reference shows none; tests can bring it back).
    float soft = LookSoft(cover, heavy, L.blurGain, LookDry(wAround, z));
    float3 colour = water * alpha;
    [branch] if (soft > 0.004f) {
        colour = colour * (1.0f - soft) + SampleSceneSmooth(uv, 4.0f) * soft;
        alpha = soft + alpha * (1.0f - soft);
    }
    colour /= max(alpha, 1e-4f);
    float3 result = lerp(base, colour, LookAlphaCurve(alpha)); // (the reference's curve: thin water counts for a little more)
    if (L.sparkTone >= 0.5f) result += sparks * (LookSparkToneScale(max(sparks.r, max(sparks.g, sparks.b))) * shownAll);
    return result;
}

// ------------------------------------------------------------------ the reference water's glass material (RR_COMPOSITE_LOOK 2)
// The user's reference built (common/fxw_rules.hlsli: the rules and where they come from; the user, 2026-11-16:
// "um rebuild exato da versão do reference"). The water is the reference water's own maps (g_fxFinal, g_fxFog, g_fxWipers), not
// this plugin's height map and field: the variants composite_fx.hlsl and composite_fx_side.hlsl.

// The micro droplets as small caps (the reference: a detail texture of small lenses): the share of the pixel under one and its
// surface's tilt there. The places and sizes of LookMicro.
float FxMicro(float2 g, float footprint, float density, out float2 tilt) {
    float2 cellF = g / kMicroCell;
    int2 cell0 = (int2)floor(cellF);
    float best = 0.0f;
    tilt = float2(0.0f, 0.0f);
    [unroll] for (int dy = -1; dy <= 1; ++dy)
        [unroll] for (int dx = -1; dx <= 1; ++dx) {
            int2 c = cell0 + int2(dx, dy);
            uint h = rr_hash2((uint)c.x * 73856093u, (uint)c.y * 19349663u);
            if (rr_unorm(h) >= density) continue;
            uint h2 = rr_hash(h), h3 = rr_hash(h2), h4 = rr_hash(h3);
            float r = lerp(kMicroRMin, kMicroRMax, rr_unorm(h4) * rr_unorm(h4));
            float2 rel = g - (float2(c) + 0.2f + 0.6f * float2(rr_unorm(h2), rr_unorm(h3))) * kMicroCell;
            float aa = max(footprint, 1e-5f);
            float share = saturate((r - length(rel)) / aa + 0.5f) * saturate(r / aa);
            if (share > best) {
                best = share;
                tilt = clamp(rel / r, -1.0f, 1.0f) * 0.8f;
            }
        }
    return best;
}

// ---- What the reference water's worn blades left (round 10; common/fxw_wear.hlsli) -------------------------------------------------
// The user, 2026-11-16: "ao invés de riscos, gerar o mesmo comportamento que na vida real". All of it is water, drawn as water: the film a
// worn edge leaves (a few per cent of the light it takes, its bands bending the view a little along the blade, at night a short glare
// along the blade through the lamps), the droplets it breaks into as it clears (the micro droplets' lenses, a soft halo round the lamps),
// the beads a rivulet breaks into within a few tenths of a second (lenses as the micro droplets; a line only for those tenths). The
// bands and the beads are finer than the traces map: drawn here from the blade's own defects and profile, at the pixel (the review's
// must-fix 9 and should-fix 8).
static const float kFxSmearRelief = 2.0f; // the film's bands' slope as the water's tilt (fitted on the bench)
struct FxWearOut {
    float film;      // um over a sound blade's, its bands included
    float seen;      // 0..1: how much of it shows
    float droplets;  // 0..1: the droplets a film broke into (the micro droplets' density)
    float beadShare; // a rivulet's bead: the pixel's share under it ...
    float2 beadTilt; // ... and its tilt (glass space)
    float strip;     // a fresh rivulet still a line (0..1)
    float2 relief;   // the film's bands as a lens (tilt, glass space)
    float2 radial;   // the direction along the blade at the pixel (glass space, unit)
};

FxWearOut FxWearHere(float2 g, float2 t, float footprint) {
    FxWearOut o = (FxWearOut)0;
    uint tw, th, tl;
    g_fxTraces.GetDimensions(0, tw, th, tl);
    [branch] if (tw > 1u) {
        float4 tr = g_fxTraces.SampleLevel(g_linear, t, 0.0f);
        // (when the rivulets were laid: the nearest texel's - read between two, 63.9 s and 0.1 s across the period's wrap gave 32)
        tr.w = g_fxTraces.Load(int3(clamp(int2(t * float2(tw, th)), int2(0, 0), int2(tw - 1u, th - 1u)), 0)).w;
        // What is drawn by the quality (K.fxWear.z: Low 0 .. Experimental 4; the user's rule: good performance on every preset, the
        // look first only on Ultra and Experimental): the bead rows from High, the film's relief from Ultra; on Low and Medium the
        // rivulets' water joins the micro droplets instead.
        const uint tier = (uint)clamp(K.fxWear.z, 0.0f, 4.0f);
        const bool rows = tier >= 2u;
        const float damage = saturate(K.blade.y);
        // (the smear's film: the wear's share of it in the rubber's bands, the residue's in its own smooth bands of different strength, none
        // missing - K.fxWear2.z, FxSmearProfileMix, FxSmearShadeMix; the user, 2026-11-17)
        const float wearShare = saturate(K.fxWear2.z);
        // The droplets the film broke into once all of its bands had: everywhere, no blade needed (the round's review, 8th finding:
        // the arms were looked for and the profile drawn only to give them).
        o.droplets = max(tr.y, 0.0f);
        [branch] if (!rows) o.droplets = max(o.droplets, kFxRivuletDroplets * saturate(tr.z));
        // The blade is looked for only where its film could show (its thickest band - with the default blades nowhere), where its
        // droplets bead band by band (armed: negative), or where its rivulets' rows are drawn.
        const bool filmShows = tr.x * FxSmearMostMix(damage, K.fxWear.x, wearShare) > kFxSmearSeenUm;
        const bool armed = tr.y < -0.01f;
        [branch] if (filmShows || armed || (rows && tr.z > 0.01f)) {
            // The blade whose fan holds the point (in the overlap of two fans the first: either draws its own bands and beads), on the
            // side of its park it sweeps (fxWearBlade.z +-1).
            int arm = -1;
            float rad = 0.0f, ang = 0.0f;
            [unroll] for (int a = 0; a < 4; ++a) {
                float r, an;
                const float side = K.fxWearBlade[a].z;
                const bool reach = arm < 0 && abs(side) > 0.5f && ArmPolar(g, K.fxWearArm[a].xy, K.fxWearArm[a].z, K.fxWearPanto[a], r, an) &&
                                   r >= K.fxWearBlade[a].x - 0.01f && r <= K.fxWearBlade[a].y + 0.01f;
                [branch] if (reach) {
                    const float4 sweep = g_fxStrokes[4 + a];
                    const float from = FxWrapPi(an - K.fxWearArm[a].w) * (side < 0.0f ? -1.0f : 1.0f);
                    if (from >= -0.1f && from <= (sweep.x > 0.3f ? sweep.x : kFxSweepDefault) + 0.1f) {
                        arm = a;
                        rad = r;
                        ang = an;
                    }
                }
            }
            [branch] if (arm < 0) {
                // (no blade found - the reach's margins: the mean film's own droplets)
                o.droplets = max(o.droplets, armed ? -tr.y * FxDewetShare(max(tr.x, 0.0f)) : 0.0f);
            } else {
                const uint salt = (uint)(K.fxWearBlade[arm].w + 0.5f);
                const uint truck = asuint(K.wipe.y);
                const float inner = K.fxWearBlade[arm].x, full = K.fxWearBlade[arm].y;
                const float4 panto = K.fxWearPanto[arm];
                const float4 st = g_fxStrokes[arm];
                // Which pass laid it: this stroke's if after it began, else the one before (a point is passed once a stroke) - its
                // beads and bands are that pass's, the same all along it.
                const float age = FxAge(K.fxWear.w, tr.w);
                const bool thisStroke = age <= FxAge(K.fxWear.w, st.z) + 0.02f;
                const uint count = (uint)max(st.x, 0.0f);
                const uint laidStroke = thisStroke || count == 0u ? count : count - 1u;
                const uint dirLaid = (st.y > 0.0f) == thisStroke ? 1u : 0u;
                // Along the blade (the bands lie across it) and along the sweep, at the pixel: the blade's own direction (a pantograph's
                // fixed one; an arm's at the angle it passes the point - with an offset not the pivot's direction), and the way it moves
                // there (a pantograph's whole blade along its arm's circle).
                const float2 radial = panto.x > 0.0f ? float2(cos(panto.y), sin(panto.y)) : float2(cos(ang), sin(ang));
                const float2 tangent = float2(-sin(ang), cos(ang));
                const float arc = FxWrapPi(ang - K.fxWearArm[arm].w) * ArmSpeedRadius(panto, rad);
                o.radial = radial;
                // R1: the film in its bands; the bands as a lens where it shows
                const float film = max(tr.x, 0.0f);
                o.film = film * FxSmearProfileMix(rad, salt, truck, laidStroke, damage, FxClawBump(rad, inner, full), K.fxWear.x, wearShare);
                o.seen = FxSmearSeen(o.film) * FxSmearShadeMix(rad, salt, truck, laidStroke, wearShare);
                [branch] if (tier >= 3u && o.seen > 0.0f) {
                    const float h = 0.001f;
                    const float plus = FxSmearProfileMix(rad + h, salt, truck, laidStroke, damage, FxClawBump(rad + h, inner, full), K.fxWear.x, wearShare);
                    const float minus = FxSmearProfileMix(rad - h, salt, truck, laidStroke, damage, FxClawBump(rad - h, inner, full), K.fxWear.x, wearShare);
                    o.relief = radial * (kFxSmearRelief * film * 1e-6f * (plus - minus) / (2.0f * h) * saturate(4.0f * o.seen));
                }
                // ... and the droplets it breaks into: band by band as each thins through kFxDewetUm (the round's review, 4th finding: all
                // at once when the mean crossed it), all of it once its thickest band has (positive, above)
                o.droplets = max(o.droplets, armed ? -tr.y * FxDewetShare(o.film) : 0.0f);
                // R2: the beads of the rivulets laid at the rubber's defects (one row a defect, centred on it, as wide as it), and at a torn
                // piece's edges
                [branch] if (rows && tr.z > 0.01f) {
                    const float wear = K.wipe.x;
                    const int cell = (int)floor(rad / kStreakCell);
                    [loop] for (int k = -1; k <= 1; ++k) {
                        const BladeDefect d = StreakDefectAt(salt, cell + k, laidStroke, dirLaid, wear, truck);
                        [branch] if (d.kind > 0.0f && !(d.kind > 1.5f && wear < 0.02f)) {
                            const FxBead b = FxBeadRow(rad - d.s, arc, FxRivuletWidth(d.width, damage), tr.z, age,
                                                       rr_hash3(laidStroke, salt, (uint)(cell + k + 4096)), footprint);
                            if (b.share > o.beadShare) {
                                o.beadShare = b.share;
                                o.beadTilt = b.tilt.x * radial + b.tilt.y * tangent;
                            }
                            o.strip = max(o.strip, b.strip);
                        }
                    }
                    const float tear = K.fxWear.y;
                    [branch] if (tear > 0.0f) {
                        const float centre = FxTornCentre(salt, truck, laidStroke, inner, full, tear), width = FxTornWidth(tear);
                        [loop] for (int e = 0; e < 2; ++e) {
                            const float edge = centre + (e == 0 ? -0.5f : 0.5f) * width;
                            const FxBead b = FxBeadRow(rad - edge, arc, 0.0015f, tr.z, age, rr_hash3(laidStroke, salt, 9973u + (uint)e), footprint);
                            if (b.share > o.beadShare) {
                                o.beadShare = b.share;
                                o.beadTilt = b.tilt.x * radial + b.tilt.y * tangent;
                            }
                            o.strip = max(o.strip, b.strip);
                        }
                    }
                }
            }
        }
    }
    return o;
}

// The light a worn blade's film adds at night (the lamps' map g_lights; and a sun in view, which is in it too): the film's bands stretch
// every lamp into a short glare along the blade - across the arcs -, as long as the film is thick. More with the panel's Night glare;
// more taps on the higher qualities. Only what the spreading brings beside a light is added - none over the light itself or a wide
// bright area -, at night (by the game's clock, K.fxLook2.y), its colour kept under the white (the bench by day: a bright
// overcast sky's patches between the leaves passed for lamps and the glare showed white bars and blobs - "diminuir o brilho", the
// user's round-9b rule).
float3 FxWearLight(float2 uv, float2x2 glassToPx, FxWearOut wear) {
    float3 light = float3(0.0f, 0.0f, 0.0f);
    uint lw, lh, ll;
    g_lights.GetDimensions(0, lw, lh, ll);
    // (only by night proper: the lamps' map takes small bright things for lamps already at dusk - common/look_water.hlsli LookLampFrom
    // -, and on the bench's overcast day the patches of sky between the trees passed for lamps 400 times the white: the glare drew a
    // bright arc along the film's thickest band. By the game's clock, K.fxLook2.y (sim::NightShare), as the fine droplets' halo: the
    // outside's mean light, K.fogAmbient - some 0.01 at night and 0.06 to 0.2 by day on the bench -, has another scale in the game's
    // picture, so it could not be trusted to tell night there)
    const float night = saturate(K.fxLook2.y);
    [branch] if (lw > 1u && K.optics2.y > 0.0f && night > 0.0f) {
        const float top = (float)ll - 1.0f;
        const float3 far = LightsTap(clamp(uv, 0.0015f, 0.9985f), max(top - 2.0f, 0.0f));
        [branch] if (dot(far, float3(0.2126f, 0.7152f, 0.0722f)) > 0.02f) {
            const float3 here = LightsTap(clamp(uv, 0.0015f, 0.9985f), 1.0f);
            const float glare = wear.seen * 0.35f * K.optics2.y;
            [branch] if (glare > 0.001f) {
                const float2 dirPx = mul(glassToPx, wear.radial);
                const float dirLen = length(dirPx);
                const float2 along = dirLen > 1e-6f ? dirPx / dirLen * (clamp(0.004f * wear.film, 0.0f, 0.06f) * K.screen.y) * K.screen.zw : float2(0.0f, 0.0f);
                const uint tier = (uint)clamp(K.fxWear.z, 0.0f, 4.0f);
                const uint taps = tier == 0u ? 4u : (tier == 1u ? 6u : (tier == 2u ? 8u : (tier == 3u ? 12u : 16u)));
                float3 sum = float3(0.0f, 0.0f, 0.0f);
                float weights = 0.0f;
                [loop] for (uint k = 0u; k < taps; ++k) {
                    const float s = (float)k / (float)(taps - 1u) - 0.5f;
                    const float w = 1.0f + 1.0f / (float)taps - abs(2.0f * s);
                    sum += w * LightsTap(clamp(uv + along * s, 0.0015f, 0.9985f), 1.0f);
                    weights += w;
                }
                light += glare * max(sum / max(weights, 1e-4f) - here, 0.0f);
            }
            // (the droplets a film broke into spread the lamps into a halo through the micro droplets' own scatter - FxLook's
            // scatterFilm takes their density, the worn blade's droplets included: no second halo here)
        }
    }
    light *= night;
    return light * LookSparkToneScale(max(light.r, max(light.g, light.b)));
}

// ---- The micro droplets of the reference water's micro map (round 11; common/fxw_micro.hlsli) ------------------------------------
// The user, 2026-11-16: "as reais que funcionavam e ficavam acumuladas no vidro onde não bate muita chuva". The map holds where and how
// many (the rain's small drops landing where no water stands, taken by runners and blades, drying); they are drawn as the classic look's
// MicroDroplets drew its field - cells of kMicroCell, at most one droplet each, as many as the coverage asks for, a lens of the world
// turned over with a dark rim and a glint -, the density, the radius and the places (the generation) read at each cell's CENTRE, so that
// every pixel of a droplet agrees on it, and LINEARLY by the share of the pixel a droplet covers: through the reference's sat(2c - 1) a
// droplet showed only when its radius passed half the pixel's footprint (16 % of them at 1080p). No veil: what the lattice does not hold of
// the coverage is not drawn as an even haze (the user's rule, 2026-11-13: outside only the rain and real droplets).
struct FxDots {
    float share;   // of the pixel under the droplet that covers most of it
    float3 colour; // what that droplet shows
    float density; // the share of the cells holding one, the four cells' mean (the forward scatter's input)
    float marked;  // 1: that droplet is one a runner left (FxMicroTrail) - it lies on the runner's own fresh track, drawn over its film
};
FxDots FxMicroDots(float2 g, float2 uv, float2x2 glassToPx, float footprint, float3 behind, uint tier) {
    FxDots o;
    o.share = 0.0f;
    o.colour = behind;
    o.density = 0.0f;
    o.marked = 0.0f;
    uint mw, mh, ml;
    g_fxMicro.GetDimensions(0u, mw, mh, ml);
    // (the water's glass point, as GlassToTex; the cells lie on the water, not on the glass: a followed door window's water moves with its
    // glass - K.fxWindow.y, its whole move made - and its droplets with it, as the classic's LeftDroplet; laid on the pane they stood still
    // while the glass slid, or were dealt anew at each step)
    const float2 gw = g + float2(0.0f, gWinDraw + K.fxWindow.y);
    // (the 2 x 2 cells round the pixel's nearest corner: a droplet of at most 0.35 of a cell centred in its middle 60 % reaches at most
    // 0.15 of a cell into a neighbour)
    const int2 first = (int2)floor(gw / kMicroCell - 0.5f);
    const float aa = max(footprint, 1e-5f);
    float2 bestRel = float2(0.0f, 0.0f);
    float bestR = 1.0f;
    [unroll] for (uint k = 0u; k < 4u; ++k) {
        const int2 c = first + int2(k & 1u, k >> 1u);
        const float2 centre = (float2(c) + 0.5f) * kMicroCell - float2(0.0f, K.fxWindow.y); // (where the map holds it now)
        const float2 tc = float2(centre.x / K.glass.x + 0.5f, 1.0f - centre.y / K.glass.y);
        const uint v = g_fxMicro.Load(int3(clamp(int2(tc * float2(mw, mh)), int2(0, 0), int2(mw - 1u, mh - 1u)), 0));
        const float density = FxMicroDensity(FxMicroCover(v));
        o.density += 0.25f * density;
        // (performance, 2026-11-17: a cell of no density holds no dot whatever its hash - rr_unorm is never below 0 -, so the hash only
        // where the test can pass)
        [branch] if (density > 0.0f) {
            const uint h = rr_hash3((uint)c.x * 73856093u, (uint)c.y * 19349663u, FxMicroGeneration(v));
            [branch] if (rr_unorm(h) < density) {
                const uint h2 = rr_hash(h), h3 = rr_hash(h2), h4 = rr_hash(h3);
                // (the droplets a runner left: the classic's radius rule from their size - FxTrailDropletRadius; none where it is spent)
                const float rMm = FxMicroTrail(v) ? FxTrailDropletRadius(FxMicroRadius(v), rr_unorm(h4), rr_unorm(rr_hash(h4)))
                                                  : FxMicroDotRadius(FxMicroRadius(v), rr_unorm(h4));
                const float r = 1e-3f * max(rMm, 0.0f);
                const float2 rel = gw - (float2(c) + 0.2f + 0.6f * float2(rr_unorm(h2), rr_unorm(h3))) * kMicroCell;
                const float share = saturate((r - length(rel)) / aa + 0.5f) * saturate(r / aa);
                if (share > o.share) {
                    o.share = share;
                    bestRel = rel;
                    bestR = r;
                    o.marked = FxMicroTrail(v) ? 1.0f : 0.0f;
                }
            }
        }
    }
    [branch] if (o.share > 0.0f) {
        const float t = saturate(length(bestRel) / bestR);
        // The cap images the world behind it turned over and shrunk: the scene a few radii away on the other side, softened (High and
        // up; below, the pixel's own scene).
        float3 lens = behind;
        [branch] if (tier >= 2u) {
            const float2 lensPx = mul(glassToPx, -bestRel * 3.0f);
            lens = g_scene.SampleLevel(g_linear, clamp(uv + lensPx * K.screen.zw, 0.0015f, 0.9985f), max(2.0f, gFogLod)).rgb;
        }
        // Its rim turns the cabin's dark into view: by its steepness on a droplet the picture resolves; one under half a pixel is mostly
        // that dark total-reflection ring.
        const float rim = bestR < 0.5f * aa ? LookSmallDark(gLookDusk) : 0.7f * smoothstep(0.55f, 1.0f, t);
        float3 drop = lerp(lens * 0.92f, gLookCabin, rim);
        // A glint where the outside's light reflects off the cap's upper side (High and up).
        [branch] if (tier >= 2u) {
            const float2 glintRel = bestRel / bestR - float2(-0.3f, 0.35f);
            const float glint = saturate(1.0f - length(glintRel) / 0.28f);
            const float sky = K.fogAmbient.w > 0.5f && !PerfOff(8192u) ? Luma(K.fogAmbient.rgb) : Luma(SampleSceneSmooth(float2(0.5f, 0.2f), 6.0f));
            drop += sky * glint * glint * 0.6f;
        }
        o.colour = drop;
    }
    return o;
}

// What shows of the reference water in the pixel (round 11): the reference reads its map a texel a pixel and shows sat(2 cover - 1) of
// what it reads; a pixel of ours spans up to two of its texels at 1080p on the higher qualities, and a drop narrower than the pixel fell
// under the half and was gone - drizzle's fine drops above all. Taken at four points of the pixel at the level half the pixel asks for
// and averaged (look 1's LookShown, 2026-11-15): a small drop shows by the share of the pixel it covers. With it, the share of what
// shows that is a drop's body the slope's reads cannot resolve as a lens (FxUnresolved; `wide`: High and up).
struct FxShown {
    float shown;
    float unresolved;
};
FxShown FxShownAt4(float2 g, float2 dgdx, float2 dgdy, float lodCrisp, float rain, float micro, bool wide) {
    FxShown o;
    o.shown = 0.0f;
    o.unresolved = 0.0f;
    [unroll] for (uint k = 0u; k < 4u; ++k) {
        const float2 tk = GlassToTex(g + kLookPoints[k].x * dgdx + kLookPoints[k].y * dgdy);
        const float4 fk = g_fxFinal.SampleLevel(g_linear, tk, lodCrisp);
        const float bk = FxBody(fk.w, rain);
        const float sk = FxCoverAlpha(FxCover(micro, FxAmount(fk.z, bk)));
        o.shown += 0.25f * sk;
        [branch] if (wide && sk * bk > 0.004f) o.unresolved += 0.25f * sk * bk * FxUnresolved(g_fxFinal.SampleLevel(g_linear, tk, lodCrisp + 2.0f).w, fk.w);
    }
    return o;
}

// The parts of FxLook a test can leave out to time them (SimOverrides::perfMask, rain_lab --perf-mask; 2026-11-17, the user: Low and
// Experimental gave the same frame rate - the presets sized the water's maps, while the composite, per pixel at the output, cost the
// same on every preset): 1048576 the lamps (sparks, the film's and the droplets' halo), 2097152 the mirror, 4194304 the scene read
// plain (one trilinear read in place of the smooth cubic one of the coarse levels), 8388608 the procedural micro droplets.
static const uint kFxPerfLamps = 1048576u, kFxPerfMirror = 2097152u, kFxPerfScenePlain = 4194304u, kFxPerfMicro = 8388608u;
float3 FxScene(float2 uv, float level) {
    float3 c;
    [branch] if (PerfOff(kFxPerfScenePlain)) c = g_clean.SampleLevel(g_linear, uv, level).rgb;
    else c = SceneAtLevel(uv, level);
    return c;
}
float3 FxLook(float2 g, float2 uv, float2x2 glassToPx, float footprint, float2 dgdx, float2 dgdy, int pane, float3 ray, float3 base) {
    LookNumbers L = LookLoad();
    // The panel's Refraction, Distortion, Reflection and Light glints (K.optics; 2026-11-18, the user: "só estão funcionando no Legacy"):
    // gains on this look's own numbers, exactly 1 at the panel's defaults (1.0, 0.5, 0.5, 0.7) - the look as built there. Refraction
    // scales the lens's bend, Distortion the thin film's softening and a worn blade's bend, Reflection the mirror's share, Light glints
    // the lamps' sparks and the film's scattered light.
    const float panelRefr = max(K.optics.x, 0.0f);
    const float panelDist = max(K.optics.y, 0.0f) * 2.0f;
    const float panelRefl = max(K.optics.z, 0.0f) * 2.0f;
    // (Light glints: half the look's sparks at the panel's 0.7 - players found the drops' rims at night too bright, the user halved them
    // on 2026-11-18 -, the look as first built at 1.4)
    const float panelGlint = max(K.optics.w, 0.0f) / 1.4f;
    L.refrLight *= panelRefr;
    L.refrHeavy *= panelRefr;
    L.spark *= panelGlint;
    L.sparkSmall *= panelGlint;
    // (Reflection: the mirror below shows the outside ahead, blurred - near what the drop shows through it, so alone it barely changed
    // the picture, 0.04 % of the pixels at 2 on the bench. A drop too small for its own lens mirrors the cabin's dark by night: that
    // share follows it too)
    L.lensRing = saturate(L.lensRing * panelRefl);
    uint fw, fh, levels;
    g_fxFinal.GetDimensions(0, fw, fh, levels);
    float3 result = base;
    [branch] if (fw > 1u) {
        float top = (float)levels - 1.0f;
        float2 t = GlassToTex(g);
        float lod = clamp(log2(max(footprint * (float)fw / K.glass.x, 1.0f)), 0.0f, top);
        float4 fin = g_fxFinal.SampleLevel(g_linear, t, lod);
        float4 around = g_fxFinal.SampleLevel(g_linear, t, min(lod + 2.5f, top));
        // (the thick water moves with a followed door window's glass by whole texels of its own coarser map: K.fxWindow.z waits)
        float2 fogWiped = g_fxFog.SampleLevel(g_linear, GlassToTex(g + float2(0.0f, K.fxWindow.z)), 0.0f);
        float fog = fogWiped.x, wiped = fogWiped.y; // (wiped: how lately a blade passed here)
        float rain = L.rain;
        float trail = fin.z, drops = fin.w;
        // How much of a drop's body, and of water, stands here.
        float body = FxBody(drops, rain);
        float amount = FxAmount(trail, body);
        // The micro droplets. Round 11: from their own map (FxMicroDots, below) - the rain's small drops landing where no water stands,
        // taken by runners and blades, drying -, no longer this gate (rounds 2-10: where the glass around is dry and no blade has just
        // passed, by the vehicle's wet memory), which lit the same cells of any dry glass at once in any rain: the "estéticas" the user did
        // not want. It comes back only without the map or for an A/B (perf mask 262144); thick water keeps its many small lenses
        // (FxMicroInFog) and a worn blade's film its droplets (FxWearHere).
        uint mw, mh, ml;
        g_fxMicro.GetDimensions(0u, mw, mh, ml);
        const bool microMap = mw > 1u && !PerfOff(262144u);
        const uint tier = (uint)clamp(K.fxWear.z, 0.0f, 4.0f); // (0 Low .. 4 Experimental)
        // (round 10: by the glass's wet memory - the rain's share while it rains, then fading over a minute and a half: a drying film
        // beads into micro droplets after the rain too; it was sat(4*rain), and they went the instant the rain stopped)
        float microGate = microMap ? 0.0f : FxMicroDry(max(0.9f * around.z, around.w)) * saturate(1.0f - wiped) * saturate(1.0f - trail) * saturate(K.fxLook2.x);
        // (K.optics2.w: the panel's Small droplets)
        float density = saturate(max(microGate * (0.4f + 0.6f * saturate(2.0f * fog)) * min(K.optics2.w, 2.5f), FxMicroInFog(fog)));
        // What worn blades left (round 10, FxWearHere): the droplets their film broke into join the micro droplets - not held back
        // behind a passing blade: they are what it left -, their rivulets' beads are lenses as the micro droplets (a fresh rivulet, for
        // its first tenths of a second, a thin cylinder of water).
        FxWearOut wear = FxWearHere(g, t, footprint);
        density = max(density, saturate(wear.droplets) * 0.8f * min(K.optics2.w, 2.5f));
        float2 microTilt = float2(0.0f, 0.0f);
        float micro = 0.0f;
        // (its cells on the water, as FxMicroDots's: a followed door window's water moves with its glass - K.fxWindow.y, 0 elsewhere)
        [branch] if (density > 0.01f && !PerfOff(kFxPerfMicro)) micro = FxMicro(g + float2(0.0f, gWinDraw + K.fxWindow.y), footprint, density, microTilt);
        [branch] if (wear.beadShare > micro) {
            micro = wear.beadShare;
            microTilt = wear.beadTilt;
        }
        // (round 11: the micro map's droplets, under the water as the classic drew them - on the base the water lies over, linearly by
        // the share of the pixel each covers. Not looked for where water covers the pixel, nor on a pane whose map holds none - K.fxLook2.z,
        // FxWater::MicroShows: four reads a pixel cost 0.045 ms on Low at 90 km/h with the map empty; the round's review, finding 3)
        FxDots dots = (FxDots)0;
        dots.colour = base;
        [branch] if (microMap && K.fxLook2.z > 0.5f && amount < 0.999f) dots = FxMicroDots(g, uv, glassToPx, footprint, base, tier);
        base = lerp(base, dots.colour, dots.share * (1.0f - amount) * (1.0f - dots.marked));
        float cover = FxCover(micro, amount);
        // (performance, 2026-11-17: what decides whether this pixel shows any of the water is worked out first, and a pixel with nothing
        // to show - no water shown (shown 0: the water's alpha is then 0, and FxAlphaCurve(0) is exactly 0), no thick water's layer, no
        // scattered light, no spark, no worn blade's film - ends here with the base, exactly what the full chain below returns for it.
        // The bend, its blurred view, the mirror and the lamps - none of which the gate reads - only for the pixels that show some.)
        // (round 11: what shows of the water taken at four points of the pixel where it spans more than a texel of the map - a small
        // drop by the share of the pixel it covers -, and the share of it a lens the slope cannot resolve: FxShownAt4; perf mask 524288:
        // the one read of rounds 1-10, for an A/B)
        float shown = FxCoverAlpha(cover), wideShare = 0.0f;
        [branch] if (lod > 0.0f && !PerfOff(524288u)) {
            const FxShown s4 = FxShownAt4(g, dgdx, dgdy, clamp(log2(max(0.5f * footprint * (float)fw / K.glass.x, 1.0f)), 0.0f, top), rain, micro, tier >= 2u);
            shown = s4.shown;
            wideShare = LookUnresolvedShare(s4.unresolved * L.lensless, shown);
        } else {
            // (a pixel inside a texel of the map - the glass nearest the eye, on High above all, its map coarser: the lens a drop too
            // small for the slope's reads shows, from the pixel's own read - the round's review; Ultra and Experimental only: it cost
            // +0.03 ms on High parked, and the user's rule puts visuals above performance on those two presets alone)
            [branch] if (tier >= 3u && !PerfOff(524288u) && shown * body > 0.004f)
                wideShare = LookUnresolvedShare(shown * body * FxUnresolved(g_fxFinal.SampleLevel(g_linear, t, min(lod + 2.0f, top)).w, drops) * L.lensless, shown);
        }
        // A stuck, drying sheet - the thin film the user means (rounds 6-9): told by its width - a drop's track is one drop wide, a
        // sheet ten millimetres and more: the trail read over 12 mm keeps a quarter of a track and all of a sheet -, by no drop
        // standing within some 5 mm (the bodies and their halos stamp the trail channel too), by no thick water and no blade just
        // passed.
        float texelM = K.glass.x / (float)fw;
        float trailWide = g_fxFinal.SampleLevel(g_linear, t, clamp(log2(0.012f / texelM), 0.0f, top)).z;
        float dropsNear = g_fxFinal.SampleLevel(g_linear, t, clamp(log2(0.005f / texelM), 0.0f, top)).w;
        float sheet = smoothstep(0.30f, 0.65f, trailWide) * (1.0f - smoothstep(0.02f, 0.10f, dropsNear)) * (1.0f - saturate(8.0f * fog - 0.8f)) *
                      saturate(1.0f - wiped);
        // A drying sheet scatters a few per cent of the light behind it forward, spread around the lamps and a low sun in view - taken
        // from the view it spreads, in the lamp's own colour (no white blobs); more with the panel's Night glare. Only added: a film does
        // not darken the glass (water on glass, if anything, lets more light through), so by day with no lamp it changes nothing.
        // (round 10b: and the micro droplets too fine for a pixel - a drying film beads into them, rain keeps dry glass misted with
        // them -, at half the film's gain: their lenses spread a lamp into a soft round halo some three or four times its size, the
        // more of them the more; the halo follows the fine water, not the lamp - the reference's tunnel lamp behind a beaded corner).
        // Only in the dark, by the game's clock (K.fxLook2.y, sim::NightShare): by day the light map holds the bright sky too, and the
        // halo spread it over everything as a haze (bench 10b: +1.8 grey levels mean, trees washed out against the sky) - the user wants
        // no haze. (The frame's mean light could not tell it: its scale differs between the game's picture and the bench's.)
        const float darkness = saturate(K.fxLook2.y);
        // (round 11: the halo follows the micro map's droplets - their cells' density round the pixel -, the thick water's lenses and a
        // worn blade's droplets as before)
        const float scatterFilm = (sheet * saturate(2.0f * trail - 1.0f) + 0.5f * darkness * max(density, dots.density) * (1.0f - amount)) * 0.06f * (0.5f + K.optics2.y);
        // Thick water: the view replaced by a blurred one.
        float layer = FxBlurLayer(fog, cover, wiped, 0.0f, FxBlurDry(around.w, trail));
        // (the gate, above: each test the negation of the condition under which the chain below adds to the base; a block, not a return -
        // fxc takes an early return here for a result that may stay unset)
        result = base;
        [branch] if (!(!(shown > 0.0f) && !(layer > 0.004f) && !(scatterFilm > 0.001f) &&
                       !((dots.share > 0.0f || wideShare > 0.004f) && darkness > 0.0f && L.sparkSmall > 0.0f) && !(wear.seen > 0.0f))) {
        // The normal's tilt (x along the pane, y up it): the map's slope in a drop's body; a micro droplet's own. (round 12: none on thin
        // water - the reference gives a film a tenth of the slope, and its outline and drying patches bent the view into bright little
        // rims; the user: a real thin film "simplesmente desfoca um pouco o que estiver atrás e é tão fina que não tem essa captação de
        // luz na bordinha". The film's softening is below, by `level`)
        // (the review: FxNormalStrength kept wherever a body stands - 0.2 and up as rounds 1-11, a drop's rims as steep as before -, none
        // on thin water)
        float strength = FxNormalStrength(body) * saturate(5.0f * body);
        float2 tilt = strength * float2(fin.x * 2.0f - 1.0f, 1.0f - fin.y * 2.0f);
        tilt = lerp(tilt, microTilt, micro * (1.0f - amount));
        float tiltLen = min(length(tilt), 0.999f);
        float nz = sqrt(1.0f - tiltLen * tiltLen);
        // The bend: a share of the picture for a unit of the normal, against the tilt, with no distance in it.
        float scale = lerp(L.refrLight, L.refrHeavy, rain);
        float2 dirPx = mul(glassToPx, tilt);
        float dirLen = length(dirPx);
        float2 toward = dirLen > 1e-9f ? dirPx / dirLen : float2(0.0f, 0.0f);
        float2 bendUv = -toward * (tiltLen * scale);
        bendUv *= ParallaxScale(uv, bendUv);
        // How blurred the scene is read: by how fast the bend changes across the pixel (the sampler's own level of the bent
        // coordinates, in the reference) and the reference's bias - sharp on clear glass, soft in thick water.
        float screenPx = max(K.screen.x, K.screen.y);
        float4 finX = g_fxFinal.SampleLevel(g_linear, GlassToTex(g + dgdx), lod);
        float4 finY = g_fxFinal.SampleLevel(g_linear, GlassToTex(g + dgdy), lod);
        // (on the water's smaller picture, K.lowRes: the bend's change across a pixel of the OUTPUT - each of its texels is a point the
        // output's pixels are brought up from, and read as blurred as across its own wider pixel, the lens's view inside every drop
        // went to a pale blob: the bench at 4K, scales 0.4 to 0.75)
        float fold = scale * screenPx * strength * 2.0f * max(length(finX.xy - fin.xy), length(finY.xy - fin.xy)) * PixelScale();
        float level = clamp(log2(1.0f + fold) + FxBlurBias(fog, drops), 0.0f, 9.0f);
        // (round 12: a thin film softens the view behind it a little - a level and a half of the scene's mips -, by how much of it shows:
        // its edge fades with its own alpha, so it draws no line. The scene's read only: `level` stays the water's own for the lamps
        // and the halo read from it below - raised, the halo spread a lamp over a whole drying sheet: a big blob on the bench)
        // (the review: by the film alone - every drop stamps a trail under its body, so FxNoBody spread it into the drops' cores - and
        // the film takes no light: kFxTransmit's 5 % only under a body, or its outline stayed crisp)
        const float sceneLevel = max(level, 1.5f * panelDist * (1.0f - body) * saturate(2.0f * trail - 1.0f));
        float3 through = FxScene(clamp(uv + bendUv, 0.0015f, 0.9985f), max(sceneLevel, gFogLod)) * lerp(1.0f, kFxTransmit, body);
        // The mirror's numbers (the lamps below read them too).
        float noBody = FxNoBody(drops, trail);
        float fresnel = saturate(FxFresnel(nz, noBody));
        float steep = FxSteep(nz);
        float aw = max(noBody, fresnel) * shown;
        // The lamps. In the reference the picture the water bends is not clipped at white: a rim, whose tilt is near all of it,
        // reads the picture a quarter to a half of it away, sharp, and where a lamp stands there the rim shows a spark of it. This
        // picture is clipped: what the lamps hold above white comes from their own map (g_lights, PSLights), read at the same place.
        {
            uint lw, lh, lightLevels;
            g_lights.GetDimensions(0, lw, lh, lightLevels);
            [branch] if (lw > 1u && L.spark > 0.0f && !PerfOff(kFxPerfLamps)) {
                const float lv = clamp(level - 1.0f, 0.0f, (float)lightLevels - 1.0f);
                [branch] if (tiltLen > 0.05f)
                    through += L.spark * LightsTap(clamp(uv + bendUv, 0.0015f, 0.9985f), lv);
                // (round 12: round 10's lamp bent into a thin wavy line at a drying sheet's edges is gone - the "bordinhas brilhantes" the
                // user saw at night round the lamps: a real thin film catches no light at its edge)
            }
        }
        // The mirror: the outside where the water faces, by the tilt and not by the view; a rim too steep for the picture shows it too.
        float3 water = through;
        [branch] if ((fresnel > 0.004f || steep > 0.004f) && !PerfOff(kFxPerfMirror)) {
            float3 mirrored = LookMirror(pane, tilt, nz, ray, L.mirrorEdge) * L.reflGain;
            // (the panel's Reflection: the mirror's share, not the water's alpha - at 0 the drops still show, by their bend alone)
            water = lerp(through, kFxSteepDim * mirrored, saturate(steep * panelRefl));
            water = lerp(water, mirrored * (0.5f + 0.5f * noBody), saturate(fresnel * panelRefl));
        }
        // (round 11: a drop narrower than the slope's reads is a lens all the same - it shows what such a lens shows on the whole, the
        // outside around it far and wide, dimmed, and by night mostly the cabin's dark: look 1's LookUnresolvedShare. By the slope alone it
        // showed the glass behind it unbent, a flat clear dot)
        [branch] if (wideShare > 0.004f) {
            float3 lensWide = FxScene(uv, max(log2(max(K.screen.y, 16.0f)) - 3.0f, gFogLod)) * (kFxTransmit * kLookWideDim);
            lensWide = lerp(lensWide, gLookCabin, LookLensRing(gLookDusk, L.lensRing));
            water = lerp(water, lensWide, wideShare);
        }
        // (round 10: the round 6-9 sheet light - a Schlick sheen of the outside, a 0.45 alpha floor and the lamps' glow - is gone: it
        // was ours, not the reference's, and read as bright smears ("diminuir o brilho", the user). The drying film shows as the
        // reference shows it: its own alpha and slight refraction, the lamps bent at its edges (above), the micro droplets it beads
        // into as it dries (the wet memory), and the little light it scatters forward (below))
        float alpha = aw;
        // (the drying sheet's scattered light, scatterFilm, and the thick water's layer: worked out above, for the gate)
        float3 colour = water * alpha;
        [branch] if (layer > 0.004f) {
            colour = colour * (1.0f - layer) + SampleSceneSmooth(uv, 4.0f) * layer;
            alpha = layer + alpha * (1.0f - layer);
        }
        colour /= max(alpha, 1e-4f);
        result = lerp(base, colour, FxAlphaCurve(saturate(alpha)));
        [branch] if (scatterFilm > 0.001f) {
            uint lw3, lh3, lightLevels3;
            g_lights.GetDimensions(0, lw3, lh3, lightLevels3);
            const float3 spread = (lw3 > 1u && L.spark > 0.0f && !PerfOff(kFxPerfLamps))
                                      ? L.spark * LightsTap(clamp(uv + bendUv, 0.0015f, 0.9985f),
                                                            clamp(level + 3.5f - kLightsLodShift, 0.0f, (float)lightLevels3 - 1.0f))
                                      : float3(0.0f, 0.0f, 0.0f);
            result += scatterFilm * spread;
        }
        // (round 11: each micro droplet, and each drop too small for a lens of its own, catches the lamps within its cone - a spark of the
        // lamps around, by its share of the pixel, its colour kept under the white; by night by the game's clock, as the halo: by day the
        // lights' map holds the bright sky too. The micro droplets take look 1's mist share of it (L.mistSpark): with the small drops'
        // whole spark each, the glass round every lamp at night was a field of bright dots - bench)
        [branch] if ((dots.share > 0.0f || wideShare > 0.004f) && darkness > 0.0f && L.sparkSmall > 0.0f) {
            uint lw4, lh4, ll4;
            g_lights.GetDimensions(0, lw4, lh4, ll4);
            [branch] if (lw4 > 1u && !PerfOff(kFxPerfLamps)) {
                const float3 lamps = LightsTap(clamp(uv, 0.0015f, 0.9985f), clamp(log2(max(L.sparkReach * K.screen.y, 2.0f)) - 1.0f - kLightsLodShift, 0.0f, (float)ll4 - 1.0f));
                // (round 12: a runner's droplets spark on its own fresh track too - by the bodies there, not the track's water)
                const float3 sparks = L.sparkSmall * darkness * (L.mistSpark * dots.share * lerp(1.0f - amount, 1.0f - body, dots.marked) + wideShare * FxAlphaCurve(saturate(alpha))) * lamps;
                result += sparks * LookSparkToneScale(max(sparks.r, max(sparks.g, sparks.b)));
            }
        }
        // A worn blade's film over the whole of it (after the water's own alpha - a smear has none of its own: the review's must-fix
        // 4): its bands bend the view under them a little along the blade (Ultra and Experimental: FxWearHere), the share of the light
        // it takes (5 % at most), the view behind softened a little (A/B only, none as built: the user retired the film's veil on
        // 2026-11-09), and at night its glare along the blade round the lamps.
        [branch] if (wear.seen > 0.0f) {
            // (the bend as the difference it makes to the view: as a tilt of the water it was weighed by the water's alpha - none where
            // only the film lies - and never showed: the round's review, 5th finding)
            const float reliefLen = length(wear.relief);
            [branch] if (reliefLen > 1e-6f) {
                const float2 reliefPx = mul(glassToPx, wear.relief);
                const float reliefPxLen = length(reliefPx);
                float2 reliefUv = reliefPxLen > 1e-9f ? -reliefPx / reliefPxLen * (min(reliefLen, 0.05f) * scale * panelDist) : float2(0.0f, 0.0f);
                reliefUv *= ParallaxScale(uv, reliefUv);
                const float reliefLevel = max(level, gFogLod);
                result = max(result + (SceneAtLevel(clamp(uv + reliefUv, 0.0015f, 0.9985f), reliefLevel) -
                                       SceneAtLevel(clamp(uv, 0.0015f, 0.9985f), reliefLevel)) * (kFxTransmit * wear.seen),
                             0.0f);
            }
            const float veil = 0.35f * wear.seen * saturate(K.fxWear2.x);
            [branch] if (veil > 0.001f) result = lerp(result, SceneAtLevel(clamp(uv, 0.0015f, 0.9985f), level + 1.5f) * kFxTransmit, veil);
            result *= 1.0f - (1.0f - kFxTransmit) * wear.seen;
            // The light its bands and droplets scatter (kFxSmearHaze): what the view round the point sends through it over a few degrees and
            // more - the scene without the cabin at levels 5 and 7, some 1 to 5 degrees at 1080p - comes to the eye with the point's own: over a
            // dark thing beside the bright sky the smear is a milky band, over the sky itself nearly nothing changes, and it is as uneven as
            // the film's bands. Light the scene itself has, by day and by night (round the lamps, a milky glow along with the glare below);
            // no colour or brightness of its own, nothing where the smear does not show.
            const float haze = saturate(K.fxWear2.y) * wear.seen; // (kFxSmearHaze; a test's own: 'override wearhaze')
            [branch] if (haze > 0.001f) {
                const float3 around = 0.5f * (SceneAtLevel(clamp(uv, 0.0015f, 0.9985f), max(level, 5.0f)) +
                                              SceneAtLevel(clamp(uv, 0.0015f, 0.9985f), max(level, 7.0f)));
                result = lerp(result, around * kFxTransmit, haze);
            }
            result += FxWearLight(uv, glassToPx, wear);
        }
        } // (the gate's block)
        // (the droplets a runner has just left lie on its own fresh track, its film broken up: over the water, by the share of the pixel no
        // drop's body holds - under the film they showed only once it had dried, 0.75-6 s later; the trail droplets' review, finding 1)
        result = lerp(result, dots.colour, dots.share * dots.marked * (1.0f - body));
    }
    return result;
}

float4 CompositeColor(VSOut i) {
    float2 ndc = float2(i.uv.x * 2.0f - 1.0f, 1.0f - i.uv.y * 2.0f);
    if (PerfOff(128u)) gCorrect = false;
    else CameraCorrection();
    ReadWindowNow();
    // Derivatives first: no gradient operation may follow the contact map's atomics (ps_5_0).
    float zGlass;                            // view depth of the glass point
    float2 g = RayOnPane(ndc, zGlass);       // glass coordinates (m)
    float hz = zGlass > 0.0f ? 1.0f : 0.0f;  // the ray meets the pane's plane in front
    int pane = (int)(K.paneInfo.x + 0.5f);
    float2 duv = i.uv * K.depthRect.xy + K.depthRect.zw;
    // The game's own glass (its glass draws replayed into the glass buffer): water only where the truck's glass is the
    // visible surface, belongs to the cabin and, with the pane test, to this pane (the nearest of the panes' planes whose
    // rectangle holds its point) - the real shape of every window of any truck, without the gauge covers, mirrors or the
    // other windows. Read before the derivatives, which follow the glass where it is this pane's.
    bool paneTest = K.view.z > 0.5f && K.view.w > 0.5f;
    // The game's glass shapes this pane's water - but not a windshield the game draws as glass in part only (the Volvo FH
    // 2021's tinted top band, w = -1): the depth alone then tells its glass, and every pixel takes the point where its view
    // ray meets the plane, the band as the clear glass below it.
    bool glassMask = K.view.z > 0.5f && K.view.w > -0.5f;
    // For the derivatives below, the glass depth is also read bilinearly (giSmooth): its reciprocal is linear on the screen over a
    // flat facet of glass, so between the texel centres of a glass buffer coarser than the picture (a render scale, an upscaler) it
    // gives the glass's own depth, while the nearest texel's (gi) stands still over each texel. With that one the derivatives lost the
    // glass's turn away from the screen: at a 50 % scale the drawn footprint read 0.94 of the plane's on flat glass on the plane and
    // down to 0.56 seen obliquely (rain_lab --depth-scale 0.5). At a full-size buffer the two reads are the same.
    float2 gi = float2(0.0f, 0.0f);
    float giSmooth = 0.0f;
    [branch] if (K.view.z > 0.5f) {
        gi = g_glass.SampleLevel(g_point, duv, 0);
        giSmooth = g_glass.SampleLevel(g_linear, duv, 0).y;
    }
    float glassZ = gi.y > 0.0f ? 1.0f / gi.y : 1e9f;
    bool hasGlass = glassZ < kMaxCabinGlass;
    [branch] if (hasGlass) hasGlass = !DitheredGlass(duv); // (HLSL does not short-circuit: the four reads on glass pixels only)
    // (the pixel's pane, told once: the windshield's pass records its wiper contact by it as well - RecordContact)
    bool paneOwn = false;
    [branch] if (paneTest && glassZ < kMaxCabinGlass) {
        // (performance, 2026-11-17: NearestPane gives a slot only for a point inside that slot's rectangle - every way it returns one
        // needs OnPaneRect of it - or the windshield by the link to its own glass, LinkReach on: the call, and its depth read, only
        // where it can give this pass's own pane; elsewhere paneOwn stays false, as the call would have left it)
        float3 pOwn = ToModel(float3(ndc.x * FovTan().x, ndc.y * FovTan().y, 1.0f) * glassZ);
        [branch] if (OnPaneRect(pane, pOwn) || (pane == 0 && LinkReach() > 0.0f)) paneOwn = NearestPane(ndc, glassZ, CoverGlass(duv, glassZ), 1) == pane;
    }
    bool mine = hasGlass && (!paneTest || PerfOff(256u) || paneOwn);
    // (glass of the windshield showing through a gap beyond its own seal is not its window: neither water nor condensation)
    [branch] if (!kSidePane && mine && paneTest && pane == 0) mine = !BeyondWindshieldFrame(i.uv, ndc, glassZ);
    // (a strip of a side pane's glass that its frame encloses is no window either - GlassSliver. A window by the engine's pane asks
    // below, where it knows which of its glass rides with the window: the strip beside the Scania Touring's opening is another
    // pane's glass - the salon's or a cab window's rectangle reaches it -, and the rule asked of the door's pane alone left it as
    // it was, session e311.)
    [branch] if (kSidePane && mine && paneTest && glassMask && EngineDoor(pane) < 0 &&
                 GlassSliver(pane, ToModel(float3(ndc.x * FovTan().x, ndc.y * FovTan().y, 1.0f) * glassZ)))
        mine = false;
    // Glass the game declares and does not draw (K.declared): where the view ray meets this pane's plane inside that rectangle and
    // the outside shows through - nothing of the cabin there, in front of the plane or behind it - the pixel is this pane's glass,
    // at the plane's own depth. The frame round the opening, a seat or a belt in front of it hide it as they would hide glass.
    [branch] if (!hasGlass && paneTest && K.declared.y > K.declared.x && zGlass > 0.0f && K.depth.w > 0.5f) {
        bool inRect = g.x >= K.declared.x && g.x <= K.declared.y && g.y >= K.declared.z && g.y <= K.declared.w;
        if (inRect && SceneViewDepth(g_depth.SampleLevel(g_point, duv, 0)) > zGlass + 0.3f) {
            hasGlass = true;
            mine = true;
            glassZ = zGlass;
            giSmooth = 1.0f / zGlass;
        }
    }
    // The condensation's glass: this pane's, and also its glass with something lying on the outside that the pane test gave to
    // no pane, or that hides the game's glass (ReadGlassAround) - the condensation is inside the glass, whatever lies out
    // there. No water there, as before: a blade squeezes it away.
    bool mineFog = mine;
    // What lies outside the glass is seen through the condensation, which is on the glass's inside (2026-11-12, the user: "resolver de
    // uma vez por todas o problema das palhetas e objetos que são renderizados na frente da condensação"). The condensation lies
    // exactly where the water may: this pane's own glass by the same test (`mine`), nothing more. (Until 2026-11-13 it also took glass
    // the game draws with something within kCoverGap behind it that the water's test gives to no pane - meant for a blade lying on the
    // glass off its pane's plane -, and before that a thin thing near a blade's line: both laid the veil over the cabin's things in front
    // of the Scania Touring's windshield, where no drop was drawn - "se as gotas de chuva não renderizam errado, pq a condensação que tá
    // usando a mesma lógica de detecção de vidro está renderizando por cima dessas desgraças?", "o wiper do para-brisa continua fazendo
    // a condensação renderizar por cima dos elementos internos", the user, 2026-11-13. A blade the water's test leaves out shows
    // unveiled, as it shows dry.)
    bool fogOff = false; // (the Fog view's half blue: none kept off any more)
    // A pixel of this pane's glass carries the water of its own point of glass - where the game's glass lies, projected
    // onto the pane - not of the point where its view ray meets the pane's plane, which slides over glass that leaves
    // the plane (a windshield's curved ends) as the head moves.
    bool ownGlass = mine && glassMask;
    // (... unless the windshield's water lies on the flat of its pane: FlatWater, `override flatwater 1`)
    bool flatWater = !kSidePane && pane == 0 && glassMask && FlatWater();
    float3 ray = float3(ndc.x * FovTan().x, ndc.y * FovTan().y, 1.0f); // view space at depth 1
    // ... but a wiper. It lies on the glass's OUTSIDE, and the water's test leaves its pixels out (glass with something opaque
    // right behind it is a cover's, NearestPane; a blade whose model stands a hair in front of the glass's hides the game's
    // glass altogether) - the blade then crossed the veil as if it were inside the cabin: "os wipers ... eles passam sobrepondo
    // ela" (the user, 2026-11-14; session fc01: the Scania Touring's blade sharp and black on the fogged windshield). With the
    // engine's own blades (K.engineBlade) the wiper is told for what it is: the thing this pixel shows, taken straight down onto
    // the pane as the engine takes its blade there, lies on a blade's line or on its arm's (NearEngineWiper), and it stands
    // where a wiper does - behind this pane's glass, or thin and at the glass's depth where its model hides the glass
    // (ThinOnGlass), or not in front of a windshield told by the depth alone. The cabin's things in front of the glass are
    // neither: no game glass lies in front of them, and they are not thin at its depth.
    // A thing with no game glass in front of it passes for a blade when it is thin and at the glass's depth (ThinOnGlass) - and a
    // coach's cabin has such things right at its windshield: the Scania Touring's gooseneck microphone, the post under its steering
    // wheel and the two caps on its dashboard stand a centimetre inside the glass, and wherever a blade's or an arm's line crossed
    // them - a parked blade's too - they took patches of the veil ("só essa pequena falha", the user's picture of 2026-11-14: grey
    // blotches on the microphone where the blades pass behind it). They are told by standing still (CabinThingAt): a thing the map
    // knows takes no veil; where the glass was seen clear, what hides it now by a wiper's line is the wiper; and what the map does
    // not know yet - it stands by a blade that has not moved - is a wiper's when it runs along the wiper's line (RunsAlongWiper).
    // (The pane's depth texture was tried for it first, session e307: the thing at least 5 mm beyond the surface it gives. That
    // surface lies a centimetre or two off the glass's: the microphone's stem read as outside and kept its patch, session e308.)
    // A blade behind the game's glass is told by that glass, as before.
    // The same pixels teach the map: every second one each way with no game glass in front of it tells the contact map where its
    // thing stands (frontBits, written after the derivatives below) - away from every wiper's line (8) or by one (16).
    bool wiperOut = false, thingRead = false, thirdBranch = false;
    uint frontBits = 0u, thingKnown = 0u;
    float2 frontAt = float2(-1.0f, -1.0f), thingAt = float2(0.0f, 0.0f);
    float wiperBeside = 1e9f; // m from the nearest wiper's line (the instrumented Fog view)
    [branch] if (!kSidePane && !mine && K.engineWipers.x > 0.5f && K.depth.w > 0.5f && zGlass > 0.0f) {
        bool teaches = K.track.x > 0.5f && glassMask && !hasGlass && OnSampleGrid(i.pos.xy, 2u);
        [branch] if (K.fog.x > 0.0f || teaches) {
            float thingZ = SceneViewDepth(g_depth.SampleLevel(g_point, duv, 0));
            [branch] if (abs(thingZ - zGlass) < 0.4f) {
                float3 thingP = ToModel(ray * thingZ);
                float2 thingQ = PaneCoords(pane, thingP);
                float2 along;
                bool byArm;
                wiperBeside = EngineWiperBeside(thingQ, along, byArm);
                thingAt = thingQ;
                thingRead = true;
                [branch] if (teaches && GlassBeside(i.uv, thingZ)) {
                    // (blades that stand: only what lies on their own lines stays untold - a cap 5 cm from a parked blade is learnt at once)
                    frontBits = wiperBeside < (K.engineWipers.y > 0.5f ? kBladeBeside + 0.005f : kThingsHold) ? 16u : 8u;
                    frontAt = GlassToTex(thingQ);
                }
                [branch] if (K.fog.x > 0.0f && wiperBeside < kBladeBeside) {
                    if (!glassMask) wiperOut = thingZ > zGlass - 0.08f;
                    else if (hasGlass) wiperOut = thingZ > glassZ - 0.005f && NearestPane(ndc, glassZ, false, 2) == pane;
                    else {
                        // (tests, `override perfmask 2048`: the map and the line's test off - ThinOnGlass alone, as it was)
                        thingKnown = PerfOff(2048u) ? 2u : CabinThingAt(thingQ);
                        // (not known and by an ARM's line: nothing - an arm stands well off the glass, its model does not hide the
                        // game's glass, and a post of the cabin standing along a parked arm's line ran along it as a blade would:
                        // the edges of the post under the Scania Touring's steering wheel, session e309)
                        [branch] if (thingKnown != 1u && ThinOnGlass(i.uv, duv, zGlass, pane))
                            wiperOut = thingKnown == 2u || (!byArm && RunsAlongWiper(pane, thingP, thingZ, along));
                        thirdBranch = true;
                    }
                }
            }
        }
        mineFog = mineFog || wiperOut;
    }
    float2 gOwn = ownGlass && !flatWater ? PaneCoords(pane, ToModel(ray * glassZ)) : g;
    float glassZSmooth = giSmooth > 0.0f ? 1.0f / giSmooth : 1e9f;
    float2 gOwnSmooth = ownGlass && !flatWater ? PaneCoords(pane, ToModel(ray * glassZSmooth)) : g;
    // A lip of the cab's glass: where a windshield's glass turns back toward the cabin up the pane. The DAF XF105's windshield - curved
    // from side to side, up to 4 cm off the pane's plane - ends at its top in a lip that bends back toward the roof within 2 cm and goes
    // on behind the roof lining: more than half of the tinted band a zoomed view shows there (session 163a: 89 of about 150 px). Its
    // points projected onto the pane at right angles put the water of 4 cm of pane on all of it, stretched up the lip - on the screen,
    // slanted drops and trails that bend ("as gotas vem na vertical e caem para a horizontal", the user, 2026-11-11). Such a pixel
    // shows the water of the glass below it carried straight on (LipGlass), as on the flat windshield the user expects there.
    // The lip is told by its lean: the glass's distance in front of the pane's plane grows by more than kLipLean .. kLipLean +
    // kLipLeanBand metres per metre up the pane (the XF105's glass below the lip: 0.02 to 0.16; its lip: 0.8 and more from its first
    // facet). A windshield's curved ends lean along the pane, not up it.
    // (The first rule, of the same day, took the point where the view ray meets the pane's plane, and only from a lean of 0.6 to 1.2
    // and 0.5 to 2.5 cm in front of the plane: the lower half of the lip kept its stretched water, and where the glass stands off the
    // plane the rest took the water of a point centimetres to the side.)
    float lipShare = 0.0f, lipLean = 0.0f;
    [branch] if (!kSidePane) {
        float3 nP = K.panePlane[pane].xyz;
        float eyeSide = dot(nP, ToModel(float3(0.0f, 0.0f, 0.0f))) - K.panePlane[pane].w;
        float dOff = ownGlass ? (dot(nP, ToModel(ray * glassZSmooth)) - K.panePlane[pane].w) * (eyeSide < 0.0f ? -1.0f : 1.0f) : 0.0f; // + toward the eye
        float2 ox = ddx(gOwnSmooth), oy = ddy(gOwnSmooth);
        float det = ox.x * oy.y - ox.y * oy.x;
        float dUp = abs(det) > 1e-12f ? (ox.x * ddy(dOff) - oy.x * ddx(dOff)) / det : 0.0f;
        // Only where the pixel's whole quad is this pane's glass: at the glass's rim, and round what stands in front of it (a
        // mirror's foot), the derivatives run into what lies beside it - one row of "lip" pixels along the Actros 2014's dashboard
        // and round its sensor housing (session 164d: about 1000 pixels a view, a third of them moved by up to 4 cm).
        float paneId = ownGlass ? (float)pane + 1.0f : 0.0f;
        bool wholeQuad = abs(ddx(paneId)) + abs(ddy(paneId)) < 0.5f;
        if (ownGlass && !flatWater && wholeQuad && K.paneRect[pane].z > 0.5f) {
            lipLean = dUp;
            lipShare = saturate((dUp - kLipLean) / kLipLeanBand);
        }
    }
    float2 dgdx, dgdy, footprintRatio;       // glass metres per pixel of the mapping drawn; footprints over the plane's
    float derivState;
    MappingDerivatives(g, gOwnSmooth, ownGlass && !flatWater && lipShare < 0.5f, glassZSmooth, i.pos.xy, dgdx, dgdy, derivState, footprintRatio);
    if (!kSidePane) RecordContact(i.pos, i.uv, ndc, paneOwn);
    // (the cabin's things in front of the windshield's glass, for the tracker's map of them: CabinThingAt)
    if (!kSidePane && frontBits != 0u && all(frontAt >= 0.0f) && all(frontAt <= 1.0f)) {
        // (only where a bit is still missing: RecordContact)
        const uint2 fi = min(uint2(frontAt * K.track.zw), uint2(K.track.zw) - 1u);
        [branch] if ((g_contact[fi] & frontBits) != frontBits) InterlockedOr(g_contact[fi], frontBits);
    }
    // (the windshield's own glass past the rectangle its water is simulated on, one pixel in four: the margins - kMarginSide above.
    // Here g is still the ray's point; before the discards below, after the last gradient operation)
    [branch] if (flatWater && K.perf.w > 0.5f && ownGlass && paneTest && hz > 0.5f && OnSampleGrid(i.pos.xy, 2u)) {
        uint was;
        g_window.InterlockedAdd(0u, 1u, was);
        float overS = abs(g.x) - 0.5f * K.glass.x, overT = g.y - K.glass.y, overB = -g.y;
        if (overS > 0.0f) g_window.InterlockedAdd(4u * (1u + min((uint)min(overS / kMarginBin, 60.0f), kMarginSide - 1u)), 1u, was);
        if (overT > 0.0f) g_window.InterlockedAdd(4u * (1u + kMarginSide + min((uint)min(overT / kMarginBin, 60.0f), kMarginTop - 1u)), 1u, was);
        if (overB > 0.0f)
            g_window.InterlockedAdd(4u * (1u + kMarginSide + kMarginTop + min((uint)min(overB / kMarginBin, 60.0f), kMarginBottom - 1u)), 1u, was);
    }
    if (kDebugViews && abs(K.glass.w - 6.0f) < 0.5f) return DepthView(i.uv);
    if (kDebugViews && abs(K.glass.w - 8.0f) < 0.5f) return GameGlassView(i.uv, ndc);
    if (kDebugViews && abs(K.glass.w - 9.0f) < 0.5f) return ContactView(i.uv);
    if (kDebugViews && abs(K.glass.w - 10.0f) < 0.5f) return float4(g_clean.SampleLevel(g_point, i.uv, 0).rgb, 1.0f); // what refracted rays read
    if (hz <= 1e-6f) discard;
    float edge = min(min(g.x + 0.5f * K.glass.x, 0.5f * K.glass.x - g.x), min(g.y, K.glass.y - g.y));
    // Far off this pane where its view ray meets its plane - unless the pixel is this pane's own glass, which a curved end
    // seen obliquely puts there (the exact test follows, on the glass's own point).
    if (!(mine && glassMask) && edge <= -0.1f) discard;
    // (performance, 2026-11-17: glass told by the game's glass buffer that is not this pane's takes no water - `behind` is cut to 0 for
    // it below and only ever multiplied after - and, with the condensation off, no veil either: the last discard drops it. Dropped here,
    // before the door window's glass and rim, the blade's contact and the rest. Not in a debug view - the Mask shows what is masked -,
    // nor on a pixel that counts a followed window's glass for its profile (1 in 16, K.paneInfo.w), nor with the condensation on.)
    [branch] if (glassMask && paneTest && !mine && !(K.fog.x > 0.0f) && !(kDebugViews && K.glass.w > 0.5f) &&
                 !(K.paneInfo.w > 0.5f && OnSampleGrid(i.pos.xy, 4u)))
        discard;

    // Only where the visible surface lies behind the glass (excludes dashboard, pillars, mirrors, wipers in front). Not
    // needed once the game's glass has been matched to this pane: its replay was depth tested against everything opaque
    // in front of the glass, while the cabin's compressed depth range would wrongly put the outside mirrors in front.
    float behind = 1.0f;
    if (K.depth.w > 0.5f && !paneTest) {
        float d = g_depth.SampleLevel(g_point, i.uv * K.depthRect.xy + K.depthRect.zw, 0);
        if (K.view.w < -0.5f) {
            // Water by the depth alone (a windshield or roof window the game does not draw as glass): the visible surface's
            // metric depth (the cabin's range through its own near plane) against the glass point. What lies beyond the
            // glass is wet even when drawn with the cabin: the Volvo FH 2021's kerb mirror, at 1.6-1.8 m in the cabin's
            // range, read 0.2 m through the main projection and stayed a dry hole in its windshield's water (the user's
            // report, 2026-11-04, 21:32; session s108).
            // As the game's own raindrops: a surface beyond the plane - the game's windshield pane, which its drops are drawn
            // on with the scene's depth test - is seen through the glass (a 1 cm ramp about it); 2.4 cm beyond it by the glass's
            // bottom, where the dashboard meets it. The Volvo FH 2021's kerb mirror lies 5 cm in front of the plane to 2 cm
            // beyond it (session s114): the game's drops cover the parts beyond, and so does the water now. Required 2.4 cm
            // beyond everywhere, it stayed dry; taken up to 5 cm in front, the sensor housing glued inside the glass's top,
            // 3-4 cm in front, took water the game's drops leave out (session s116).
            float lead = g.y > 0.06f ? 0.0f : 0.024f;
            behind = smoothstep(zGlass + lead - 0.005f, zGlass + lead + 0.005f, SceneViewDepth(d));
        } else {
            float z = LinearDepth(d);
            float zMin = max(zGlass, K.view.x); // nothing nearer than the cabin depth carries water
            behind = smoothstep(zMin + 0.2f * K.proj.z, zMin + K.proj.z, z);
        }
    }
    float seen = behind;
    if (glassMask) behind *= mine ? 1.0f : 0.0f;
    // This pane's glass as it is seen from inside, whatever lies on its outside: what the condensation is drawn on (a blade
    // squeezes the water away under it, below; the fog is on the other side of the glass).
    float inside = glassMask && mineFog ? seen : behind;
    if (wiperOut) inside = 1.0f; // (a wiper outside the glass: seen through the glass's inside, whatever the tests above say of it)
    float2 gRay = g; // where the view ray meets the pane: where RecordContact learns the static contact
    g = gOwn; // this pane's glass: its own point of glass (above)
    // A door window by the engine's pane (EngineDoorGlass): under the glass that opens, the water of that point of the glass.
    float doorCover = 1.0f;
    [branch] if (kSidePane && EngineDoor(pane) >= 0) {
        float2 doorShift;
        int doorPart = EngineDoorGlass(EngineDoor(pane), pane, g, doorShift, doorCover);
        // (the glass's rim outside its mask: its water where the pixel shows through it, none on its rubber - DoorGlassRim)
        [branch] if (ownGlass && doorCover < 0.999f) {
            float2 rimShift, toGlass;
            [branch] if (DoorGlassRim(EngineDoor(pane), g, rimShift, toGlass)) {
                bool clear = Luma(g_scene.SampleLevel(g_point, i.uv, 0).rgb) > kSeeThrough;
                // Dark: the rubber on the glass's rim - or clear glass with something dark behind it. Rubber is dark where the
                // glass beside it, 12 mm inside the mask's outline, shows the daylight; with that as dark - at night, or a dark
                // thing lying across the glass's edge - the point is glass like the glass beside it. (By its own darkness alone
                // a fence's rail left a dash of clear glass in the veil along the Scania R's rear edge, session e314, and at
                // night the whole rim went without veil.)
                [branch] if (!clear && !PerfOff(16384u)) {
                    float2 toward = normalize(toGlass);
                    float2 inside = toGlass + toward * 0.012f;
                    float3 here = ToModel(ray * glassZ);
                    float3 vIn = FromModel(here + K.paneU[pane].xyz * inside.x + K.paneV[pane].xyz * inside.y);
                    float2 uvIn = float2(0.5f + 0.5f * vIn.x / (vIn.z * FovTan().x), 0.5f - 0.5f * vIn.y / (vIn.z * FovTan().y));
                    clear = vIn.z > 0.05f && all(uvIn > 0.0f) && all(uvIn < 1.0f) &&
                            Luma(g_scene.SampleLevel(g_linear, uvIn, 0).rgb) <= 2.0f * kSeeThrough;
                    // And rubber runs ALONG the glass's edge: a centimetre up and down the rim from here it is as dark. A thin dark
                    // thing of the scenery that crosses the rim is not - the kerb's shadow line behind the Scania R's rear edge was
                    // dark where the glass 12 mm inside showed the road, passed for rubber and stayed a dash without veil (session
                    // e315; the line a little off the inward direction, so the test above missed it).
                    [branch] if (!clear) {
                        float2 along = float2(toward.y, -toward.x) * 0.010f;
                        bool darkAlong = true;
                        [unroll] for (int side = 0; side < 2; ++side) {
                            float way = side == 0 ? 1.0f : -1.0f;
                            float3 vA = FromModel(here + K.paneU[pane].xyz * (along.x * way) + K.paneV[pane].xyz * (along.y * way));
                            float2 uvA = float2(0.5f + 0.5f * vA.x / (vA.z * FovTan().x), 0.5f - 0.5f * vA.y / (vA.z * FovTan().y));
                            bool told = vA.z > 0.05f && all(uvA > 0.0f) && all(uvA < 1.0f);
                            darkAlong = darkAlong && (!told || Luma(g_scene.SampleLevel(g_linear, uvA, 0).rgb) <= 2.0f * kSeeThrough);
                        }
                        clear = !darkAlong;
                    }
                }
                if (clear) {
                    doorCover = 1.0f;
                    doorShift = rimShift;
                }
            }
        }
        // (a strip of glass the frame encloses beside the opening: no window - GlassSliver. Not asked of the glass that opens
        // itself, which is its mask's: the strip lies in what the pane keeps as fixed glass, and the test costs two reads a pixel)
        [branch] if (ownGlass && doorCover > 0.001f && doorPart != 1 && GlassSliver(pane, ToModel(ray * glassZ))) doorCover = 0.0f;
        g += doorShift;
    }
    float lipHow = 0.0f;
    [branch] if (lipShare > 0.0f) g = lerp(gOwn, LipGlass(pane, i.uv, ray, glassZ, gOwn, lipHow), lipShare); // a lip: the glass below it carried on
    float lipShift = length(g - gOwn);
    // The windshield's top where its glass rises above the rectangle (WindshieldTopRise, a bent end under a flat pane): the glass
    // from twice the rise under the rectangle's top to the rise above it shows the rectangle's water of that band, at two thirds
    // of its height - one water with no seam at the rectangle's edge and none shown twice (carried in from under the edge, as the
    // 4 cm past a pane's top are, a corner 11 cm high showed the band below it again).
    float topRise = !kSidePane && pane == 0 && !flatWater ? WindshieldTopRise(gOwn) : 0.0f;
    // (under the plane alone, with its glass past the plane's reach taken where it runs on - WindshieldLinked -, the rise by this point's
    // own distance from the plane, as NearestPaneOr gives the glass above the top: LinkTopRise)
    [branch] if (!kSidePane && pane == 0 && !flatWater && ownGlass && paneTest && LinkReach() > 0.0f && !(K.paneDepth.x > 0.0f))
        topRise = LinkTopRise(dot(K.panePlane[0].xyz, ToModel(ray * glassZ)) - K.panePlane[0].w);
    if (topRise > 0.0f && g.y > K.glass.y - 2.0f * topRise) g.y = (K.glass.y - 2.0f * topRise) + (g.y - (K.glass.y - 2.0f * topRise)) * (2.0f / 3.0f);
    // (on the flat: this pane's glass below the rectangle's bottom shows the water of the band above the edge, carried down - kFlatBottom)
    if (flatWater && ownGlass && g.y < 0.0f && g.y > -kFlatBottom) g.y += kFlatBottom;
    edge =min(min(g.x + 0.5f * K.glass.x, 0.5f * K.glass.x - g.x), min(g.y, K.glass.y - g.y));
    // Past its rectangle a pane has no water of its own. Its own glass there (NearestPane gives it up to kRectMargin past the rectangle)
    // takes the water mirrored in from inside the edge: the game's glass goes on, and a strip of it up to 4 cm stayed dry - the bottom
    // of the MAN Lion's Coach's entry door, the foot of the glass ahead of it (the user, 2026-11-13: "esse pedaço faltando"; tools/
    // gg_check.py measured it). Glass measured by depth alone keeps the cut (nothing tells its glass goes on).
    // Mirrored across a side edge (the drops still run down), but carried across the top and bottom edges: mirrored there, the drops
    // running down inside ran UP in the strip past the edge - "gota subindo contra a gravidade nas quininhas do vidro do ônibus" (the
    // user, 2026-11-13).
    // (the windshield's side ends: up to kEndMargin, SideMargin)
    float overX = abs(g.x) - 0.5f * K.glass.x, overY = max(-g.y, g.y - K.glass.y);
    // (not on the flat of the pane: its water ends where the rectangle does, as the game's own drops do)
    if (edge <= 0.0f && ownGlass && !flatWater && overX < SideMargin(kSidePane ? 1 : pane) && overY < kRectMargin) {
        float hw = 0.5f * K.glass.x;
        g.x = g.x > hw ? 2.0f * hw - g.x : (g.x < -hw ? -2.0f * hw - g.x : g.x);
        g.y = g.y < 0.0f ? g.y + kRectMargin : (g.y > K.glass.y ? g.y - kRectMargin : g.y);
        edge = max(min(min(g.x + hw, hw - g.x), min(g.y, K.glass.y - g.y)), 1e-4f);
    }
    // Past it otherwise: neither water nor condensation - the veil goes exactly as far as the water (it went on past the edge with the
    // edge's condensation, and showed where no water was).
    if (edge <= 0.0f) discard;
    // Side windows: where this pane's glass ends this frame (the window may be lowered into the door). One pixel in 16
    // counts, in its band of the pane's height, this pane's glass, an opening - no glass, the outside world right behind -
    // or the frame - no glass, something opaque within kWindowFrameReach of the pane's plane: the door's frame and trim the
    // closed glass meets, which tells the closed glass's top from a top out of the picture (src/simulation/window_reading.cpp
    // reads the profile).
    if (K.paneInfo.w > 0.5f && edge > 0.0f && OnSampleGrid(i.pos.xy, 4u) && g.y >= 0.0f && g.y < K.glass.y) {
        uint band = min((uint)(g.y / K.glass.y * kWindowBands), kWindowBands - 1u);
        // The same pixel in the pane's cells (sim::WindowCells): this pane's glass, or none - an opening or the frame. A lowered
        // window's glass is not a rectangle under its top edge (a curved or slanted edge, a strip that stays up along the frame):
        // rain lands where these cells say glass is (src/graphics/rain_system.cpp, the spawn cut).
        float cu = g.x / K.glass.x + 0.5f;
        bool inCell = cu >= 0.0f && cu < 1.0f;
        uint cell = (3u * kWindowBands + band * kWindowMapU + min((uint)(cu * kWindowMapU), kWindowMapU - 1u)) * 4u;
        uint previous;
        if (mine) {
            g_window.InterlockedAdd(band * 4u, 1u, previous);
            if (inCell) g_window.InterlockedAdd(cell, 1u, previous);
        } else if (!hasGlass && K.depth.w > 0.5f) {
            float sceneZ = SceneViewDepth(g_depth.SampleLevel(g_point, i.uv * K.depthRect.xy + K.depthRect.zw, 0));
            bool open = sceneZ > zGlass + 0.5f, frame = !open && abs(sceneZ - zGlass) < kWindowFrameReach;
            if (open) g_window.InterlockedAdd((kWindowBands + band) * 4u, 1u, previous);
            else if (frame) g_window.InterlockedAdd((2u * kWindowBands + band) * 4u, 1u, previous);
            if ((open || frame) && inCell) g_window.InterlockedAdd(cell + kWindowBands * kWindowMapU * 4u, 1u, previous);
        }
    }
    // Under a wiper blade passing over the glass the water has been squeezed away: none is drawn over it (the bow wave
    // lies just ahead of the blade, not on it). Only a passing one: the frame and pillars the glass is bonded on also lie
    // right behind it, permanently - the wiper tracker learns that contact as static - and the glass over them is wet.
    // Only while a blade may move (k.track.x 2): with the wipers off every contact is still - a parked blade, an outside
    // sun visor or mirror - and squeezed away, a dry ghost of it showed until the static map had learnt it.
    if (!kSidePane && hasGlass && K.depth.w > 0.5f && K.track.x > 1.5f) {
        float gap = SceneViewDepth(g_depth.SampleLevel(g_point, i.uv * K.depthRect.xy + K.depthRect.zw, 0)) - glassZ;
        uint sw, sh;
        g_static.GetDimensions(sw, sh);
        // Read where it was learnt (RecordContact: the glass's own point since 2026-11-13, the ray's hit before - which leaves the
        // glass's own point by up to 15 cm at the windshield's curved ends; read at the one and learnt at the other, the strip by the
        // pillars dried); off the map nothing was learnt there: taken as static, no blade.
        float2 rt = GlassToTex(gOwn);
        float2 st = saturate(rt) * float2(sw, sh);
        float learnt = any(rt < 0.0f) || any(rt > 1.0f) ? 1.0f : g_static.Load(int3(min(uint2(st), uint2(sw, sh) - 1u), 0));
        // Never seen since the map was cleared (< 0): nothing known to pass there (wiper.hlsl).
        float blade = gap >= -0.005f && learnt >= 0.0f && learnt < 0.35f ? 1.0f - smoothstep(0.02f, 0.035f, gap) : 0.0f;
        behind *= 1.0f - blade;
    }
    // A lowered door window: the pane is the closed glass moved down, its top edge at the followed height with the closed edge's
    // own shape (K.windowShape). What the game draws as glass above it is not the pane - the rim its glass leaves along the frame
    // when it goes down (the Scania 113H: a strip up the front of the opening and a line along its top) - and takes no water.
    float fogInside = inside;
    // (not a window laid by the engine's pane: its glass is told by EngineDoorGlass alone, whatever the follower last held)
    if (gWinTop > 0.0f && gWinTop < 999.0f && !(kSidePane && EngineDoor(pane) >= 0)) {
        float col = saturate(g.x / K.glass.x + 0.5f) * (float)kWindowMapU - 0.5f;
        uint c0 = (uint)clamp(floor(col), 0.0f, (float)kWindowMapU - 1.0f), c1 = min(c0 + 1u, kWindowMapU - 1u);
        float shape = lerp(K.windowShape[c0 >> 2][c0 & 3u], K.windowShape[c1 >> 2][c1 & 3u], saturate(col - (float)c0));
        float cut = gWinTop < 999.0f ? 1.0f - smoothstep(0.004f, 0.012f, g.y - (gWinTop + shape)) : 1.0f;
        // A sliding glass with a mask: cut by its outline where the glass is now (MovedSlidingGlass), the water and the veil alike.
        float moved = MovedSlidingGlass(pane, g);
        if (moved >= 0.0f) cut = smoothstep(0.3f, 0.7f, moved);
        // The lowered glass's side edges run in the frame's channels, out of sight. What shows beside the frame there, under the top
        // edge too, is the same rim (the driver's window of the Scania 113H kept a strip of it up its front edge, session 142c): the
        // pane's outer 6 cm - its 3 cm margin and 3 cm of glass - take no water while the window is down.
        cut *= smoothstep(0.045f, 0.06f, min(g.x + 0.5f * K.glass.x, 0.5f * K.glass.x - g.x));
        // Both cuts are for a model that leaves a rim of glass along the frame above its lowered glass. Without one (K.windowCut.x:
        // the pane's cells show no glass above the lowered top) what the game draws as this pane's glass IS the lowered glass,
        // corners and edge strips included: the cut by the closed edge's shape laid a step in the veil where the frame's line is
        // not the glass's (the Scania S: 2.5 cm lower over the rear half), and the 6 cm at the sides left both edges of the glass
        // clear (session fc01; the user: "os cantos simplesmente a condensação desaparece"). Only this pane's own glass: where
        // the pixel is not (glass told by the depth alone), the cuts stand.
        if (K.windowCut.x > 0.5f && ownGlass) cut = moved >= 0.0f ? smoothstep(0.3f, 0.7f, moved) : 1.0f;
        // A sliding glass with a mask is cut by its own outline, moved (above): it needs neither the sides' cut nor a rim's rule -
        // the fixed glass round it reads as "glass above the lowered top" (the Scania Touring's driver window: 30 cells, session
        // e201), and the 6 cm at its sides left the sliding glass's own edge clear.
        if (moved >= 0.0f && ownGlass && K.windowCut.y > 0.5f) cut = smoothstep(0.3f, 0.7f, moved);
        behind *= cut;
        inside *= cut;
        // The condensation cut exactly as the water: it was cut higher (as far above as the glass might have risen unseen, K.fog.w)
        // and not at the sides, and lay on the rubber of the opening above a lowered glass - "quando abre a janela a condensação fica
        // na borracha que nem é vidro" (the user, 2026-11-13).
        fogInside *= cut;
    }
    // A door window by the engine's pane (EngineDoorGlass): its opening shows neither water nor condensation - whatever glass the
    // game's model leaves stretched there -, and the glass that opens ends at its mask's outline, the water and the veil alike
    // (1 everywhere on a pane that is no such window).
    behind *= doorCover;
    inside *= doorCover;
    fogInside *= doorCover;
    // (the pane's own glass goes to its edge without fading: the glass beyond is another pane's or its mirrored margin, and a faded band
    // showed at every border between two panes; glass by depth alone fades out at the rectangle as before)
    // (on the flat of the pane the glass may go on past the rectangle's sides and top: the water thins out over 3 cm there, no hard
    // line. Not at its bottom, where the glass below takes the water carried down from just above the edge - kFlatBottom: thinned
    // there, a dry stripe would run along the edge between the two)
    float edgeFade = flatWater ? saturate(min(min(g.x + 0.5f * K.glass.x, 0.5f * K.glass.x - g.x), K.glass.y - g.y) / 0.03f)
                               : (ownGlass ? 1.0f : saturate(edge / 0.012f));
    float mask = behind * edgeFade;
    // The condensation inside the glass: the pane's cells here and the veil they make.
    float fogCells = 0.0f, fogCover = 0.0f;
    [branch] if (K.fog.x > 0.0f && !fogOff) {
        fogCells = FogCells(g);
        fogCover = FogVeil(FogGlassPoint(g), fogCells, K.glass.xy) * fogInside * edgeFade;
    }
    // (the Water view, 18, is the finished picture with the water marked: it goes through to the end)
    if (kDebugViews && K.glass.w > 0.5f && K.glass.w < 17.5f) {
        // another pane's glass: that pane's pass draws it (the Fog view shows the condensation's glass, a blade's included)
        if (paneTest && hasGlass && !mine && !(mineFog && abs(K.glass.w - 16.0f) < 0.5f)) discard;
        if (K.glass.w > 10.5f) {
            // Fog: red, the veil the condensation inside the glass is drawn with; green, its cells' amount; blue, a quarter where this
            // pane's glass is seen from inside.
            // Lip: red, how much of a lip this glass is (PSComposite's lipShare); green, how the search for the glass below it ended (1 found
            // and carried on, 0.5 found and not behind this glass, 0.15 none found); blue, how far the water drawn here was moved from this
            // glass's own point, over 5 cm. Glass that is no lip: blue alone, its lean up the pane over the lean a lip starts at.
            if (K.glass.w > 16.5f)
                return lipShare > 0.0f ? float4(lipShare, lipHow == 1.0f ? 1.0f : (lipHow == 2.0f ? 0.5f : 0.15f), saturate(lipShift / 0.05f), 1.0f)
                                       : float4(0.0f, 0.0f, saturate(abs(lipLean) / kLipLean), 1.0f);
            // (blue: a quarter where this pane's glass is seen from inside, and a half more where the veil was kept off a thing outside the
            // glass that is no blade - fogOff, NearWiper)
            // (tests, `override perfmask 4`: what cuts the veil on a door window - red, the engine door's cover (EngineDoorGlass,
            // DoorGlassRim); green, 1 where the followed window's own cut is in force (gWinTop); blue, 1 on this pane's own glass)
            // (the windshield's pass, what is no glass of its own: red, what the map of the cabin's things knows where the thing stands -
            // 1 a thing of the cabin, 0.5 the glass seen clear, 0.2 nothing; green, 1 taken for a wiper's part; blue, by a wiper's line:
            // 1 with the game's glass in front of it, 0.6 with none - the rule for a wiper that hides the glass -, 0.3 within the
            // reach nothing is learnt in while the wipers run, 0 away from the wipers)
            if (K.glass.w > 15.5f && PerfOff(4u) && !kSidePane && !ownGlass) {
                uint known = thingRead ? CabinThingAt(thingAt) : 0u;
                return float4(known == 1u ? 1.0f : (known == 2u ? 0.5f : 0.2f), wiperOut ? 1.0f : 0.0f,
                              wiperBeside < kBladeBeside ? (thirdBranch ? 0.6f : 1.0f) : (wiperBeside < kThingsHold ? 0.3f : 0.0f), 1.0f);
            }
            if (K.glass.w > 15.5f && PerfOff(4u)) return float4(doorCover, gWinTop < 999.0f ? 1.0f : 0.0f, ownGlass ? 1.0f : 0.0f, 1.0f);
            if (K.glass.w > 15.5f) return float4(fogCover, fogCells, 0.25f * fogInside + (fogOff ? 0.5f : 0.0f), 1.0f);
            // Footprint: red, the footprint the water is drawn with over the plane's, over 2 (0.5 the same); green, where its derivatives
            // come from (MappingDerivatives: 1 the drawn mapping's, 0.6 the drawn mapping's held at the clamp, 0.3 this pane's glass with
            // the plane's - the quad refused -, 0 the plane's, not this pane's glass); blue, the drawn mapping's footprint over the plane's
            // before the clamp and the refusal, over 2. Linear values (decode the picture's sRGB first).
            if (K.glass.w > 14.5f)
                return float4(saturate(0.5f * footprintRatio.x), derivState == 1.0f ? 1.0f : (derivState == 2.0f ? 0.6f : (derivState == 3.0f ? 0.3f : 0.0f)),
                              saturate(0.5f * footprintRatio.y), 1.0f);
            float blurM = max(0.6f * sqrt(abs(dgdx.x * dgdy.y - dgdy.x * dgdx.y)), K.optics3.x);
            uint dw, dh;
            g_field.GetDimensions(dw, dh);
            float4 fd = g_field.SampleLevel(g_linear, FieldTex(g), 0);
            float drownedD = saturate(1.0f - (fd.x - 4.0f) / 8.0f);
            if (K.glass.w < 11.5f) return float4(LeftDroplet(g, blurM, float2(dw, dh)).cover * drownedD, fd.z, 0.0f, 1.0f); // Droplets
            if (K.glass.w > 13.5f) {
                // Offset (the plan's 5.6 targets are read on it): red, the refraction offset the water's surface here gives, in px
                // over kOffsetViewPx (WaterColor's Snell deviation at the refraction setting, toward the far scene; total internal
                // reflection reads kOffsetViewPx); green, the water sheet's depth over kOffsetViewMm; blue, the share of the water here
                // that is a drop's - its lens radius under the sheet's 15 mm, as the taps tell them apart (sheetShare). The sheet's own
                // pixels are those with green and no blue. (Blue was the water standing above the sheet's depth over 0.3 mm: waves of
                // 0.1-0.17 mm read as drops. Red over 25 px and green over 0.3 mm clipped: a p95 of 25 px or more printed as 25, and all
                // deeper water - rivulet heads, blade bands - counted as a driven sheet; the review's R3S-3.)
                float focal = K.screen.y / (2.0f * FovTan().y);
                Surface so = SampleSurface(g, 0.0f, K.optics3.y);
                float tilt = atan(length(so.grad));
                float sinR = 1.333f * sin(tilt);
                float offPx = sinR >= 0.999f ? kOffsetViewPx : tan(asin(sinR) - tilt) * focal * K.optics.x;
                uint ow, oh;
                g_sheet.GetDimensions(ow, oh);
                float hSheet = ow > 1u ? max(g_sheet.SampleLevel(g_linear, SheetTex(g), 0).x, 0.0f) : 0.0f;
                float dropShare = (1.0f - saturate((so.radius - 6.0f) / 6.0f)) * so.cover;
                return float4(saturate(offPx / kOffsetViewPx), saturate(hSheet / kOffsetViewMm), dropShare, 1.0f);
            }
            if (K.glass.w > 12.5f) {
                // Sheet: red, the water sheet's depth over 0.3 mm; green, the sheet's cover as the resolve drew it (its contact line
                // where it crosses 0.5: the height map's cover where its lens radius is the sheet's, shaders/splat.hlsl, and the sheet
                // holds water - not a raindrop's impact sheet, drawn with the same radius); blue, its turbidity (shaders/sheet.hlsl, w).
                uint sw, sh;
                g_sheet.GetDimensions(sw, sh);
                if (sw < 2u) return float4(0.0f, 0.0f, 0.0f, 1.0f);
                float4 sheetHere = g_sheet.SampleLevel(g_linear, SheetTex(g), 0);
                float hMm = max(sheetHere.x, 0.0f);
                float4 drawnHere = g_height.SampleLevel(g_linear, GlassToTex(g), 0);
                float drawn = saturate(drawnHere.y) * saturate((drawnHere.z / max(drawnHere.y, 1e-3f) - 6.0f) / 6.0f) * (hMm > 0.003f ? 1.0f : 0.0f);
                return float4(saturate(hMm / 0.3f), drawn, saturate(sheetHere.w), 1.0f);
            }
            // Wipe: red, how recent the last pass is (3 s); green, how wet the rubber was; blue, what its lines and lace cover.
            Streaks st = WiperStreaks(g, blurM, float2(dw, dh));
            float seen = st.age < 1e8f ? 1.0f : 0.0f;
            return float4(seen * exp(-st.age / 3.0f), seen * st.water * 0.7f, saturate(3.0f * (st.lines + st.lace.cover + st.smear) * drownedD), 1.0f);
        }
        return DebugView(K.glass.w, g, i.uv, zGlass, mask);
    }
    float vis = K.glass.z * mask;
    float fogVis = K.glass.z * fogCover;
    if (vis <= 0.002f && fogVis <= 0.002f) discard;

    float det = dgdx.x * dgdy.y - dgdy.x * dgdx.y;
    if (abs(det) < 1e-16f) discard;
    gZGlass = mine && glassMask ? glassZ : zGlass; // the game's glass where it is this pane's, else the pane's plane
    float2x2 glassToPx = float2x2(dgdy.y, -dgdy.x, -dgdx.y, dgdx.x) / det;
    float footprint = sqrt(abs(det));             // glass metres per pixel
    float focalPx = K.screen.y / (2.0f * FovTan().y);

    float3 base = g_scene.SampleLevel(g_point, i.uv, 0).rgb;
    // Under the condensation the outside is the softened one - for the glass beside the water (FogSoft) and for every read the
    // water makes of it (gFogLod): the veil lies nearest the eye, over the glass and all that is on its outside.
    [branch] if (fogVis > 0.0f && !PerfOff(16u)) {
        float fogRadius = FogSoftRadius(duv, hasGlass ? glassZ : zGlass, fogVis);
        gFogLod = fogRadius > 1.0f ? log2(fogRadius) : 0.0f;
        base = FogSoft(i.uv, base, fogRadius);
    }
    float2 tc = GlassToTex(g); // the height map's drops
    uint fw, fh;
    g_field.GetDimensions(fw, fh);
    Cubic fq = CubicTaps(FieldTex(g), float2(fw, fh));
    float4 fa = g_field.SampleLevel(g_linear, float2(fq.p0.x, fq.p0.y), 0);
    float4 fb = g_field.SampleLevel(g_linear, float2(fq.p1.x, fq.p0.y), 0);
    float4 fc = g_field.SampleLevel(g_linear, float2(fq.p0.x, fq.p1.y), 0);
    float4 fd = g_field.SampleLevel(g_linear, float2(fq.p1.x, fq.p1.y), 0);
    if (PerfOff(1024u)) fb = fc = fd = fa; // (tests: one field read instead of the cubic's four)
    float4 f = fq.g0.y * (fq.g0.x * fa + fq.g1.x * fb) + fq.g1.y * (fq.g0.x * fc + fq.g1.x * fd);
    float film = f.x;
    // The flowing water sheet (shaders/sheet.hlsl): its depth here (um, read bilinearly: film-level sheet water drowns the droplets
    // and the lace under it as the film does) and the fresh water's turbidity. Its surface - the B-spline of its cells, its contact
    // line and rim, its waves (shaders/splat.hlsl PSResolveHeight) - is in the height map and refracts once, through WaterColor at each
    // tap, as any water body does: a flat sheet is clear, a wavy one bends and blurs the view by its own slopes and curvature (plan 5.4).
    // Bent a second time here as a prism of its bilinear slope, blurred by its depth and mixed toward the cone by it, the sheet read as
    // a tinted blur with its surface hidden (rain_lab spray_truck_close: the near half's detail -40 %, its saturation +37 %).
    float sheetUm = 0.0f, turb = 0.0f;
    {
        uint sw, sh;
        g_sheet.GetDimensions(sw, sh);
        if (sw > 1u) {
            float4 sv = g_sheet.SampleLevel(g_linear, SheetTex(g), 0);
            sheetUm = max(sv.x, 0.0f) * 1000.0f;
            turb = saturate(sv.w);
        }
    }
    // Where the sheet is drawn as water: from its contact line's depth (common/sheet_surface.hlsli kSheetEdgeMm) to twice it.
    float sheetCover = smoothstep(1000.0f * kSheetEdgeMm, 2000.0f * kSheetEdgeMm, sheetUm);
    // Small Droplets sets how much mist lands (the spawner's deposit): scaled here again as well, 2 made the glass four times as
    // white instead of twice.
    float micro = saturate(f.y);
    // The light the water's rims and reflections show (the dim cabin) and the night's gate below go by the outside's light of the
    // last seconds - the main view's, smoothed (K.fogAmbient, as the condensation's: FogLight) -, not by this frame's own average:
    // that one swung with where the camera looked (up at the sky, down at the dashboard), differed from one monitor's view to the
    // next, and the rims' tone and the night's halo went with it (the audit's F1, 2026-11-14; the condensation's same fault, the
    // user's report of 2026-11-13). kFrameShare of it: what the frame's average was of the outside's light with the head ahead
    // (0.61 to 0.81 in seven views of four vehicles, session e308).
    float3 avg = g_scene.SampleLevel(g_linear, float2(0.5f, 0.5f), 9.0f).rgb;
    if (K.fogAmbient.w > 0.5f && !PerfOff(8192u)) avg = K.fogAmbient.rgb * kFrameShare;
    float3 cabin = avg * 0.18f; // the dim cabin reflected by the outer water surface
    // (how dark the scene is - day: mean picture luminance 0.15, overcast rain 0.09, night 0.005 in linear light)
    float night = saturate((0.05f - Luma(avg)) / 0.03f);
    PaneView paneView = ViewOnPane(pane, ray); // (the view's own angle to the pane, for the water's optics)

    // ---- thin film: a weak prism along its thickness gradient (delta = (n - 1) * slope) plus haze when broken up.
    float fgx = fq.g0.y * (fb.x - fa.x) + fq.g1.y * (fd.x - fc.x);
    float fgy = fq.g0.x * (fa.x - fc.x) + fq.g1.x * (fb.x - fd.x); // +y on the glass is -v in the texture
    float2 filmSlope = float2(fgx, fgy) / ((fq.p1 - fq.p0) * K.glass.xy) * 1e-6f; // m per m
    float filmSlopeLen = length(filmSlope);
    float2 filmOffset = AngularOffset(mul(glassToPx, filmSlope), 0.333f * filmSlopeLen * focalPx * K.optics.y) * K.screen.zw;
    // The film's own optics - its blur, its prism, its share of unresolved droplets, its glare at night - are drawn only with
    // K.optics2.x above 0, and the plugin gives 0: a veil over the unwiped glass that the blade took off read as condensation on
    // the outside (the user, 2026-11-09). The film still runs in the simulation (drops slide on it, the blades carry it).
    bool filmVeil = K.optics2.x > 0.0f;
    float wetness = saturate(film / 12.0f) * K.optics2.x;
    // The water's unevenness blurs the world by an angle that grows with its depth, the same at every resolution: a slope of
    // 0.01 already bends light by 11 arcmin. A wiped or lightly wet glass costs nothing (Morris 1977: about 2 arcmin with wipers
    // on); a glass left to fill costs about 10 arcmin, the strokes of 20/200 letters.
    float thick = max(film - 6.0f, 0.0f);
    // Only a continuous sheet blurs. On glass a blade has just wiped, the rain that lands is still separate drops (the
    // droplets below); they join into a sheet over the next kSheetJoin seconds. Without this, a storm at speed laid a blurring
    // film within 0.2 s of each pass and stayed a blur with the wipers at their fastest (the user, 2026-11-04). Glass no
    // blade reaches, or wipers off, keeps the full blur.
    float sheetJoined = kSidePane ? 1.0f : smoothstep(0.0f, 1.0f, SinceWipe(g, float2(fw, fh)) / kSheetJoin);
    float sigmaPx = min(0.6f * thick * sheetJoined, 20.0f) * K.optics2.x * focalPx * 2.9089e-4f; // arcmin to pixels
    float blurLod = max(log2(max(sigmaPx / 0.35f, 1.0f)), gFogLod); // a mip level's box is about 0.35 x 2^level px of sigma
    float2 filmUv = clamp(i.uv + filmOffset, 0.0015f, 0.9985f);
    float3 clear = base;
    if (filmVeil && film > 0.05f) {
        if (blurLod < 2.0f) {
            clear = g_scene.SampleLevel(g_linear, filmUv, blurLod).rgb;
        } else {
            float l0 = floor(blurLod);
            clear = lerp(SampleSceneSmooth(filmUv, l0), SampleSceneSmooth(filmUv, l0 + 1.0f), blurLod - l0);
        }
    }
    // ---- the rain's film as water (K.film; common/film_relief.hlsli; the design notes stage A1): where the field holds
    // more than a wetting layer its surface bends the view - ripples that ride with the film and the rain's craters, as deep as the
    // film allows. No veil and no milk: the scene stays itself, displaced, and where the surface curves it is squeezed along one axis
    // and stretched along the other (FilmViewFootprint) - the bands of a view through running water. An even blur of what a pixel
    // cannot resolve of the relief, the first build's way, read as frosted glass.
    // The field is clamped by the blades, so the relief grows back behind a blade with the water. Not where the flowing sheet is
    // drawn (its own surface is in the height map).
    float filmDeep = film * K.film3.y; // (tests: the film's depth as the relief takes it; 1 as built)
    [branch] if (K.film.x > 0.0f && filmDeep > kFilmReliefFromUm && sheetCover < 0.999f) {
        float reliefCurv;
        float4 reliefJac;
        float2 relief = FilmReliefFull(1000.0f * g, K.film2.xy, K.film.z, K.proj.w, K.film.y * K.film3.w, filmDeep, K.film.x * (1.0f - sheetCover),
                                       float3(K.film.w, K.film2.z, K.film2.w), K.film4.xyz, reliefJac, reliefCurv);
        float2 slope = filmSlope + relief;
        float slopeLen = length(slope);
        [branch] if (slopeLen > 1e-5f) {
            // (n - 1) x the slope x the focal length, in pixels; the Distortion setting scales it, 1 at its default of 0.5
            float bendPx = 0.333f * 2.0f * K.optics.y * focalPx;
            float2 reliefOff = AngularOffset(mul(glassToPx, slope), bendPx * slopeLen) * K.screen.zw;
            // (what stands right behind the glass - a blade, a mirror's housing - barely moves: ParallaxScale)
            float reliefNear = ParallaxScale(i.uv, reliefOff);
            reliefOff *= reliefNear;
            // The bend's change across the pixel (pixels of scene a pixel of screen): the slope's change over the glass (1/mm) along the
            // glass this pixel's two steps span, turned to the screen as the bend itself is.
            float2x2 reliefJs = float2x2(reliefJac.x, reliefJac.y, reliefJac.z, reliefJac.w);
            float2 stepX = mul(glassToPx, mul(reliefJs, dgdx)), stepY = mul(glassToPx, mul(reliefJs, dgdy));
            float4 view = FilmViewFootprint(1000.0f * bendPx * footprint * reliefNear * K.film3.x * float4(stepX.x, stepY.x, stepX.y, stepY.y));
            float squeeze = min(view.x, K.film3.z), lesser = min(view.y, squeeze); // (K.film3.z: 64 px as built)
            float2 reliefUv = clamp(i.uv + reliefOff, 0.0015f, 0.9985f);
            // As many reads along the squeezed axis as keep each no longer than twice the lesser squeeze (one where the scene is
            // stretched or as it is, eight at most), each at the level of its own length: the scene's detail across that axis stays.
            float tapCount = clamp(ceil(squeeze / max(2.0f * lesser, 2.0f)), 1.0f, 8.0f);
            float tapLod = max(log2(max(max(squeeze / tapCount, lesser), 1.0f)), gFogLod);
            // (where the scene is stretched - one row or column of it over several pixels - a little of its detail across the
            // stretch goes too: read sharp, a stretched patch of foliage stood as a comb of one-pixel strokes, bench 2026-11-15)
            tapLod = max(tapLod, 0.75f * saturate(1.0f - lesser));
            float2 tapStep = view.zw * (squeeze / tapCount) * K.screen.zw;
            // What stands right behind the glass - a wiper blade, a mirror's foot - is not what the squeeze gathers: the bend moves
            // the far scene only (ParallaxScale), so a read that lands on such a thing is left out. Without this the pixels above a
            // parked blade took the blade's dark into their reads and its edge stood ragged (session e411, the Volvo FH 2024's and
            // the Scania Touring's blades).
            bool tapDepth = tapCount > 1.5f && K.depth.w > 0.5f && gZGlass > 0.0f && gZGlass < 1e8f;
            float3 squeezed = float3(0.0f, 0.0f, 0.0f);
            float squeezedShare = 0.0f;
            [loop] for (float ft = 0.0f; ft < tapCount; ft += 1.0f) {
                float2 tapUv = clamp(reliefUv + tapStep * (ft + 0.5f - 0.5f * tapCount), 0.0015f, 0.9985f);
                float tapShare = 1.0f;
                [branch] if (tapDepth) {
                    float tapZ = SceneViewDepth(g_depth.SampleLevel(g_point, tapUv * K.depthRect.xy + K.depthRect.zw, 0));
                    tapShare = smoothstep(0.15f, 0.5f, saturate((tapZ - gZGlass) / max(tapZ, 1e-3f)));
                }
                squeezed += tapShare * g_clean.SampleLevel(g_linear, tapUv, tapLod).rgb;
                squeezedShare += tapShare;
            }
            // (every read on such a thing: the pixel's own bent read, as without a squeeze)
            [branch] if (squeezedShare > 1e-3f) clear = squeezed / squeezedShare;
            else clear = g_clean.SampleLevel(g_linear, reliefUv, gFogLod).rgb;
        }
    }

#if RR_COMPOSITE_LOOK == 2
    // The reference water (FxLook above): its own maps and its own material; nothing of this pane's height map or field is drawn.
    gLookCabin = cabin;
    gLookDusk = LookDusk(Luma(avg));
    // (a followed door window's glass ahead of its water by less than a step of the water's maps: read that much higher - K.fxWindow.x)
    float3 color = FxLook(g + float2(0.0f, K.fxWindow.x), i.uv, glassToPx, footprint, dgdx, dgdy, pane, ray, base);
#elif RR_COMPOSITE_LOOK
    // The water's look rebuilt after the user's reference (LookWater above): the variants composite_look.hlsl and
    // composite_look_side.hlsl hold this in place of the look until 2026-11-15 (the #else below, down to the night's glare), and
    // RainSystem::Impl::Composite picks them by the look in use. Two shaders and not a branch in one: with both looks in this one
    // function fxc ran out of stack on the windshield's variants (exit 0xC00000FD, 2026-11-15).
    // (the trail channel and its change over the glass, from the field's four reads as the film's above)
    float2 trailPerM = float2(fq.g0.y * (fb.z - fa.z) + fq.g1.y * (fd.z - fc.z), fq.g0.x * (fa.z - fc.z) + fq.g1.x * (fb.z - fd.z)) /
                       ((fq.p1 - fq.p0) * K.glass.xy);
    // (the droplets the running drops left, on nearly dry glass only - where the film has built up they are part of it: the same
    // places, sizes and rule as the look until now draws them by)
    float leftCover = 0.0f;
    [branch] if (max(max(fa.z, fb.z), max(fc.z, fd.z)) > 0.02f && film + sheetUm < 12.0f)
        leftCover = LeftDroplet(g, max(0.6f * footprint, K.optics3.x), float2(fw, fh)).cover * saturate(1.0f - (film + sheetUm - 4.0f) / 8.0f);
    gLookCabin = cabin;
    gLookDusk = LookDusk(Luma(avg));
    gLookJoined = sheetJoined;
    float3 color = LookWater(g, i.uv, glassToPx, footprint, dgdx, dgdy, pane, ray, f.z, trailPerM, micro, leftCover, base);
#else
    // ---- unresolved water: micro droplets, plus the film field (impacts beyond the particle budget and trail deposits).
    // Glass is only partially wetted, so that water is a dense population of tiny drops rather than a smooth sheet:
    // its equivalent thickness becomes droplet coverage (~60 um covers 63 % with ~0.5 mm caps). The covered share of
    // the pixel shows the cone average. A film beyond kSheetDrops above that onset is a sheet running over the glass: it
    // blurs and bends the view (above) but adds no more droplets. Taken as droplets all the way, rain at speed turned the
    // glass milky white within three seconds (rain_lab road90: +0.07 brighter, 44 % of the contrast left).
    float3 cone = PerfOff(64u) ? cabin : ConeAverage(i.uv, focalPx, cabin);
    float filmDrops = filmVeil ? 1.0f - exp(-min(thick, kSheetDrops) / 60.0f) : 0.0f;
    clear = lerp(clear, cone, filmDrops * 0.85f);
    // (the micro droplets as droplets, not as a veil of their average: MicroDroplets)
    float microCover = 0.0f;
    [branch] if (micro > 0.002f && !PerfOff(2u)) clear = MicroDroplets(g, i.uv, micro, footprint, glassToPx, clear, cabin, microCover);

    // ---- drops: taps over a disc (defocus radius, at least the pixel footprint), Vogel spiral with golden angle. Each
    // tap shows its drop's lens at the blur its magnification gives (WaterColor): a drop narrower than a pixel blurs into
    // the average of the cone it images by itself.
    float radius = max(0.6f * footprint, K.optics3.x);
    float texel = K.optics3.y;
    float lod = clamp(log2(max(radius * 0.7f / texel, 1.0f)), 0.0f, K.optics3.z - 1.0f);
    float stepM = texel * exp2(lod);
    float3 color = clear;
    float4 coarse = g_height.SampleLevel(g_linear, tc, min(lod + 2.0f, K.optics3.z - 1.0f));
    float coarseCover = coarse.y;
    float dropCover = 0.0f, dropOnly = 0.0f, sheetSlope2 = 0.0f;
    if (coarseCover > 1e-3f && !PerfOff(1u)) {
        uint n = (uint)K.optics3.w;
        // As many taps as the defocus disc has pixels to show: four, and two more a square pixel of the disc, up to the quality's. A disc
        // within one pixel - a glass in focus - shows with five taps what twelve showed (the Experimental preset's twelve everywhere cost
        // a windshield filling the picture 2.4 ms at 1080p, the MAN Lion's Coach's door window 2.3 ms - session sd08; the user,
        // 2026-11-13: "reduz a GPU"); only a disc several pixels wide, glass far out of focus, takes them all.
        // (in the picture's pixels: with a render scale above 1 the game shrinks the scene to the picture, and a scene drawn at 1920x2160
        // for a 1080-line picture took four times the taps a pixel of what the player sees needs - the user's settings, 2026-11-13)
        float discPx = radius / max(footprint * max(K.perf.y, 1.0f), 1e-6f);
        n = min(n, (uint)clamp(ceil(4.0f + 2.0f * discPx * discPx), 3.0f, 64.0f));
        // Water around here that is all sheet (its 15 mm lens radius, no drop's few mm): half the taps show it (plan 5.4 and 8.3). Each
        // tap integrates its part of the pixel where the waves fold the refracted picture (WaterColor: the spread of its own footprint and
        // the offset's change across it): three taps read almost unfiltered gave a grain at the pixel's scale, 1.2-1.5 times the clean
        // scene's energy at 0.5-1 px over a pass's sheet (the review's R3S-1); filtered they give 0.9-1.1 times it (rain_lab spray_truck_80
        // and spray_truck_close, High 60, fix3b), and all six taps where the first one folds the picture kept more detail (1.1-1.24) at more
        // cost, with no difference to see at three times the size.
        if (coarse.z >= 12.0f * coarseCover) {
            n = max(n / 2u, 3u);
            // Where its sub-texel roughness spreads the view over 1.5 px or more (common/sheet_surface.hlsli SheetRoughOf: a fresh hit, a sheet
            // the rain churns and the air drives), its taps read nearly the same blurred scene, each a B-spline of two mips: half of them
            // again (the review's RV4-6).
            if (0.333f * focalPx * K.optics.x * SheetRoughOf(coarse.z / max(coarse.y, 1e-3f)) >= 1.5f) n = max(n / 2u, 2u);
        }
        float tapM = 2.0f * max(radius, 0.5f * footprint) * rsqrt((float)n); // the glass (m) a tap's part of the pixel's disc spans
        float mmPerPx = 1000.0f * footprint;
        float rot = Ign(i.pos.xy) * 6.2831853f;
        float3 acc = float3(0.0f, 0.0f, 0.0f);
        [loop] for (uint k = 0; k < n; ++k) {
            float r = radius * sqrt((k + 0.5f) / n);
            float a = k * 2.3999632f + rot;
            Surface s = SampleSurface(g + r * float2(cos(a), sin(a)), lod, stepM);
            float3 w = clear;
            float sheetShare = saturate((s.radius - 6.0f) / 6.0f); // a tap on the sheet (drawn with a radius of 15 mm), not a drop
            // (The rain that falls on the drawn sheet joins it - shaders/sheet.hlsl, the events pass - and its droplets merge into its water:
            // no mist is drawn over the sheet. The rain shows there by its impacts on the sheet's surface, its churn in the sheet's sub-texel
            // roughness, which WaterColor spreads; the mist drawn over the sheet at 0.45 of the bare glass's, and its own blur left out,
            // made the view sharper the moment the spray covered the glass - the review's RV4-1.)
            if (s.cover > 1e-3f) w = WaterColor(s, i.uv, glassToPx, focalPx, cabin, tapM, footprint, sheetShare, paneView);
            // Edge softness: toward 1 only the drop's core shows the world, its rim fades into the glass (not the sheet's: no feather at
            // its contact line).
            float alpha = s.cover * lerp(1.0f, smoothstep(0.0f, 0.5f, s.core), K.style.z * (1.0f - sheetShare));
            float3 tap = lerp(clear, w, alpha);
            // The sheet's contact line in screen space (common/sheet_surface.hlsli SheetLineBands): from the line inward its meniscus
            // shows the dim cabin - a dark band -, and beyond it the rim's lens shows the stretch of the scene its slopes sweep - the rim's
            // band -, each as wide as it is on screen held to 1-2 px, the dark one as strong as the share of a pixel it covers (a 40 um
            // film's meniscus darkens a 1080p pixel by a tenth; the review's RV4-5), measured along the line's normal on screen (the
            // review's R4S-6), box-filtered over this tap's part of the pixel. Through the surface alone, a tenth of a millimetre in a 1.1 mm
            // texel, the line was a soft grey band 2-5 px wide (the reviews' R2V8 and R3S-5).
            float en = length(s.edgeDir);
            float2 lineNormal = en > 1e-6f ? s.edgeDir / en : float2(0.0f, 0.0f);
            float pxPerMm = en > 1e-6f ? 1e-3f * length(mul(glassToPx, lineNormal)) : 1.0f / mmPerPx;
            float lineMm = SheetLineDistance(s.edge);
            [branch] if (sheetShare * s.cover > 1e-3f && lineMm * pxPerMm > -2.0f && lineMm * pxPerMm < 2.0f * kSheetLinePxMax + 2.0f) {
                // The meniscus rises from the glass to the water behind the line: the sheet's own depth there (SheetFilmBehind: a rivulet's
                // 0.3 mm, a thin film's 40 um) or the drawn rim at the line, whichever stands higher.
                float hLine = s.h / max(s.cover, 0.05f); // the water drawn at the line: h_e and the rim
                float hMeniscus = max(hLine, min(SheetFilmBehind(g + r * float2(cos(a), sin(a)), lineNormal, lineMm), kSheetDrawCapMm));
                float2 bands = SheetLineBands(lineMm * pxPerMm, 1000.0f * tapM * pxPerMm, SheetMeniscusMm(hMeniscus) * pxPerMm,
                                              kSheetRimReachMm * pxPerMm, 1.0f) * sheetShare;
                tap = lerp(tap, cabin, bands.x);
                // The rim's lens images the scene its slopes sweep - up to (n - 1) x its slope x the focal length, a few px on a thin film's
                // rim, tens on a driven sheet's - into its band: that stretch of the scene averaged, the mip of its spread (a uniform's sigma,
                // 0.29 of its width; common/sheet_surface.hlsli SheetRimSweepPx). A weak rim shows its own neighbourhood and vanishes; the wide
                // cone's average drawn for every rim outlined each thin film's patch (the review's RV4-5).
                [branch] if (bands.y > 1e-3f) {
                    float sweep = SheetRimSweepPx(hLine - kSheetEdgeMm, 0.333f * focalPx * K.optics.x);
                    tap = lerp(tap, g_clean.SampleLevel(g_linear, i.uv, max(log2(max(kSheetSpreadPerSigma * 0.29f * sweep, 1.0f)), gFogLod)).rgb, bands.y);
                }
            }
            acc += tap;
            dropCover += s.cover;
            dropOnly += s.cover * (1.0f - sheetShare);
            sheetSlope2 += s.cover * sheetShare * dot(s.grad, s.grad);
        }
        color = acc / n;
        dropCover /= n;
        dropOnly /= n;
        sheetSlope2 /= n;
    }
    // (A fresh hit blurs the view through its craters, drawn into the sheet's surface where its turbidity is high (shaders/splat.hlsl,
    // common/sheet_surface.hlsli SheetImpacts), and through the churn under the height map's texel its impacts leave (the sheet's sub-texel
    // roughness, SheetChurnSlope), both refracted at each tap above. A blend of up to 0.2 x turbidity toward the blurred scene was an
    // overlay that only lowered the contrast, the veil the user rejected, and too weak to see: the review's R2V7.)

    // ---- droplets: under the drops, on nearly dry glass only. Where the film has built up they are part of it: drawn over a film
    // that keeps being fed, the whole pane fills with one even scatter of dots that never changes.
    float dropletsLeft = max(max(fa.z, fb.z), max(fc.z, fd.z));
    float drowned = saturate(1.0f - (film + sheetUm - 4.0f) / 8.0f);
    if (dropletsLeft > 0.02f && drowned > 0.0f) {
        Droplet d = LeftDroplet(g, radius, float2(fw, fh));
        if (d.cover > 1e-3f) {
            // No wider than the blur it shows the average of the cone it images, as the mist does. Read at one point instead, sky
            // and dark rim flip from pixel to pixel: salt and pepper.
            float3 lens = WaterColor(d.s, i.uv, glassToPx, focalPx, cabin, 2.0f * radius, footprint, 0.0f, paneView);
            color = lerp(color, lerp(cone, lens, saturate((d.s.radius * 1e-3f / radius - 1.0f) * 0.5f)), d.cover * drowned * (1.0f - dropCover));
        }
    }

    // ---- what the wiper blades leave: lines of water along their arcs and the lace they break up into, under the drops and
    // drowned by the film as the droplets are.
    if (!kSidePane && K.wipe.w > 0.5f && K.wipe.w < 1.5f && drowned > 0.0f && !PerfOff(8u)) {
        Streaks st = WiperStreaks(g, radius, float2(fw, fh));
        float under = drowned * (1.0f - dropCover);
        if (st.lines > 1e-3f) {
            // A cylindrical lens across the arc: the scene smeared over +-(n - 1) x its slope toward the pivot and away, with
            // some of the milky scatter an uneven crest adds (the cone's average).
            float dev = 0.333f * st.slope;
            float2 off = AngularOffset(mul(glassToPx, st.across), dev * focalPx) * K.screen.zw;
            // (under the condensation the scene they smear is the softened one: gFogLod - a line of water is a weak lens, and the
            // outside stood sharp along every line in the middle of the veil, session e315)
            float lodL = max(clamp(log2(max(dev * focalPx / 3.0f, 1.0f)), 0.0f, 5.0f), gFogLod);
            float3 smear = SceneAtLevel(i.uv, lodL);
            smear += SceneAtLevel(clamp(i.uv + off, 0.0015f, 0.9985f), lodL);
            smear += SceneAtLevel(clamp(i.uv - off, 0.0015f, 0.9985f), lodL);
            color = lerp(color, lerp(smear / 3.0f, cone, 0.35f), st.lines * under);
        }
        if (st.smear > 1e-3f) {
            // A worn edge's smear: a lens across the arc as a line's, but ridges of every slope up to it side by side - a
            // streak of the scene across the arc rather than three copies of it (a ghost of the car below the car, rain_lab).
            float devS = 0.333f * st.smearSlope;
            float2 offS = AngularOffset(mul(glassToPx, st.smearAcross), devS * focalPx) * K.screen.zw;
            float lodS = max(clamp(log2(max(devS * focalPx / 4.0f, 1.0f)) + 0.5f, 0.0f, 5.0f), gFogLod);
            float3 smeared = SceneAtLevel(i.uv, lodS);
            [unroll] for (int ks = 1; ks <= 2; ++ks) {
                float2 o2 = offS * (0.5f * (float)ks);
                smeared += SceneAtLevel(clamp(i.uv + o2, 0.0015f, 0.9985f), lodS);
                smeared += SceneAtLevel(clamp(i.uv - o2, 0.0015f, 0.9985f), lodS);
            }
            color = lerp(color, lerp(smeared / 5.0f, cone, 0.25f), st.smear * under);
        }
        if (st.lace.cover > 1e-3f) {
            float3 lens = WaterColor(st.lace.s, i.uv, glassToPx, focalPx, cabin, 2.0f * radius, footprint, 0.0f, paneView);
            color = lerp(color, lerp(cone, lens, saturate((st.lace.s.radius * 1e-3f / radius - 1.0f) * 0.5f)), st.lace.cover * under);
        }
    }

    // ---- night glare: bright sources scatter in wet glass (veiling halo), no artificial emission. Only against a dark scene:
    // by day the whole sky passes the threshold, and the halo added a white veil over the mist the cone average already
    // scatters (day: mean picture luminance 0.15, overcast rain 0.09, night 0.005 in linear light).
    // The water sheet scatters by its fresh air and its waves, not by its depth: a flat, clear sheet is clear at night too (plan 5.4).
    float scatter = wetness + (filmVeil ? film * 0.05f : 0.0f) + microCover * 0.5f + dropOnly * 0.5f + sheetCover * (0.3f + 0.7f * turb) + sqrt(sheetSlope2) * 20.0f;
    // (The halo is read only where it adds light. By day, and on glass with nothing to scatter, its term is zero, and its four
    // reads were spent on every pixel of wet glass all the same: stage P of the design notes, 2026-11-15.)
    float glare = K.optics2.y * night * saturate(scatter);
    [branch] if (glare > 0.0f && !PerfOff(32u)) {
        float3 halo = SampleSceneSmooth(i.uv, 5.0f);
        color += halo * saturate(Luma(halo) - 0.3f) * glare;
    }
#endif // RR_COMPOSITE_LOOK (the #else: the look until 2026-11-15)

    // Never a NaN or an infinity into the game's picture: a bad sample there turns black and spreads through its bloom. min and
    // max return the other operand when one is NaN.
    float3 result = lerp(base, color, vis);
    // ---- condensation on the inside of the glass: nearest the eye, over the glass and everything on its outside - the water, the
    // blades (FogLight: what it shows).
    // What comes through the veil is the picture above as it stands: the scene gone soft by its distance behind the glass (`base`,
    // FogSoft) and the water on the glass's outside drawn over it with its own outlines - a drop's rim, its glint, a rivulet's
    // edge lie on this very glass and stay sharp - and showing the outside no sharper than the veil leaves it (gFogLod).
    // (Two earlier ways drew the water over the SHARP scene and put it on the softened one afterwards: by its difference - a dark
    // drop in front of a bright sky took that difference off a scene gone grey and showed black, "partes pretas ... nas gotinhas,
    // como se passassem por alguma máscara preta", the user watching session e314 - and by a key on that difference, which let the
    // sharp outside through wherever water stood, session e315.)
    [branch] if (fogVis > 0.0f && !PerfOff(16u)) result = lerp(result, FogLight(i.uv, FogGlassPoint(g)), fogVis);
    result = clamp(result, 0.0f, 65000.0f);
    // Water: the finished picture - the scene, the blades behind the glass - with the drops' water marked magenta (their cover in
    // the height map) and the film and micro droplets a fainter cyan: where the water stands against the blade that is seen.
    if (kDebugViews && K.glass.w > 17.5f) {
        float4 hw = g_height.SampleLevel(g_linear, GlassToTex(g), 0);
        float4 fw = g_field.SampleLevel(g_linear, FieldTex(g), 0);
        result = lerp(result, float3(0.0f, 0.6f, 0.7f), 0.5f * saturate(fw.y + fw.x / 20.0f) * vis);
        result = lerp(result, float3(1.0f, 0.0f, 1.0f), saturate(2.0f * hw.y + hw.x) * vis);
    }
    if (K.optics2.z > 0.5f) result = LinearToSrgb(saturate(result)); // written through a plain view of an 8-bit picture
    return float4(result, 1.0f);
}

// ------------------------------------------------------------------ the reference water on a smaller picture (2026-11-17)
// (src/simulation/water_resolution.h: on Low, Medium and High the panes' passes run on a picture smaller than the output - the
// composite cost the same on every preset, per pixel at the output)
// The panes' passes: what CompositeColor gives the target, or, with K.lowRes.x, the change it makes to the pixel - its colour less
// the picture's own as the target holds it (8-bit pictures written through a plain view take the sRGB curve: CompositeColor's
// last line) - and in alpha the inverse of the scene's view depth there, for PSLowResolve to keep the change off what lies at
// another depth (the wheel, a pillar, the dashboard). A pixel the passes discard stays as cleared: alpha -1, nothing written.
float4 PSComposite(VSOut i) : SV_Target {
    float4 c = CompositeColor(i);
    [branch] if (K.lowRes.x > 0.5f) {
        float3 picture = g_scene.SampleLevel(g_point, i.uv, 0).rgb;
        if (K.optics2.z > 0.5f) picture = LinearToSrgb(saturate(picture));
        const float disparity = 1.0f / max(SceneViewDepth(g_depth.SampleLevel(g_point, i.uv, 0)), 0.05f);
        c = float4(c.rgb - picture, disparity);
    }
    return c;
}

// The change the water made on the smaller picture, brought up to each pixel of the output: the four nearest of its texels, each
// by its bilinear share and only where it saw the scene at about this pixel's depth (inverse view depths within kLowDepthTol: the
// steering wheel at 0.6 m, a pillar at 1 m, a mirror at 1.5 m and the world beyond are told apart, a branch against the sky is
// not), added to the picture's own pixel - every pixel of the scene behind the glass stays as sharp as the output. A pixel with no
// texel written round it, or none at its depth, is left as it is (discarded).
static const float kLowDepthTol = 0.15f; // 1/m
Texture2D<float4> g_lowDelta : register(t34);
float4 PSLowResolve(VSOut i) : SV_Target {
    uint lw, lh, ll;
    g_lowDelta.GetDimensions(0, lw, lh, ll);
    const float2 at = i.uv * float2((float)lw, (float)lh) - 0.5f;
    const float2 cell = floor(at);
    const float2 f = at - cell;
    const int2 b = (int2)cell;
    const int2 top = int2((int)lw - 1, (int)lh - 1);
    const float4 t0 = g_lowDelta.Load(int3(clamp(b, int2(0, 0), top), 0));
    const float4 t1 = g_lowDelta.Load(int3(clamp(b + int2(1, 0), int2(0, 0), top), 0));
    const float4 t2 = g_lowDelta.Load(int3(clamp(b + int2(0, 1), int2(0, 0), top), 0));
    const float4 t3 = g_lowDelta.Load(int3(clamp(b + int2(1, 1), int2(0, 0), top), 0));
    if (max(max(t0.a, t1.a), max(t2.a, t3.a)) < 0.0f) discard;
    const float disparity = 1.0f / max(SceneViewDepth(g_depth.SampleLevel(g_point, i.uv, 0)), 0.05f);
    const float4 w = float4((1.0f - f.x) * (1.0f - f.y), f.x * (1.0f - f.y), (1.0f - f.x) * f.y, f.x * f.y) *
                     float4(t0.a >= 0.0f ? 1.0f - smoothstep(0.5f * kLowDepthTol, kLowDepthTol, abs(t0.a - disparity)) : 0.0f,
                            t1.a >= 0.0f ? 1.0f - smoothstep(0.5f * kLowDepthTol, kLowDepthTol, abs(t1.a - disparity)) : 0.0f,
                            t2.a >= 0.0f ? 1.0f - smoothstep(0.5f * kLowDepthTol, kLowDepthTol, abs(t2.a - disparity)) : 0.0f,
                            t3.a >= 0.0f ? 1.0f - smoothstep(0.5f * kLowDepthTol, kLowDepthTol, abs(t3.a - disparity)) : 0.0f);
    const float wsum = w.x + w.y + w.z + w.w;
    if (wsum < 1e-4f) discard;
    const float3 change = (w.x * t0.rgb + w.y * t1.rgb + w.z * t2.rgb + w.w * t3.rgb) / wsum;
    float3 picture = g_scene.SampleLevel(g_point, i.uv, 0).rgb;
    if (K.optics2.z > 0.5f) picture = LinearToSrgb(saturate(picture));
    return float4(max(picture + change, 0.0f), 1.0f);
}

// ------------------------------------------------------------------ condensation on the glass beside the panes
// A pane is a rectangle on a plane; a window is not. Where the game's glass runs past a pane's rectangle - a corner the fit left
// out, the quarter light in front of a door window, a windshield's end past its bend - no pane's pass draws it. A few drops
// missing there never showed; a veil over all the glass but that strip does (the user's report, 2026-11-09). One pass over the
// picture after the panes': cabin glass that is no pane's, is no cover (a gauge's, a screen's, a mirror's: something opaque
// behind it, within kFogRestBehind), does not lie in a lowered window's opening, and lies by a pane - within kFogRestReach of its
// rectangle along its plane and near that plane - takes the condensation of that pane's nearest edge. Glass far from every pane (a bottle on the
// dashboard, a lamp's lens) takes none.
static const float kFogRestReach = 0.35f; // m beyond a pane's rectangle
static const float kFogRestFlat = 0.10f;  // m off a flat window's plane (the windshield: the panes' reach, its glass bends)
// A window is glass the outside shows through, and condensation forms on glass that is cold from the outside. The Ford Bronco's
// instrument cluster has a cover of glass under the windshield's lower edge, its screen more than kCoverGap behind it: it passed
// for window glass by the windshield and took the windshield's condensation - "o painel fica com aquela condensação que some só
// com ar condicionado", "é no vidro do velocímetro" (the user, 2026-11-10, American Truck Simulator). Two rules keep such glass out:
// what lies behind the glass is at least kFogRestBehind beyond it (a gauge's dial, a screen: nearer; the outside, the mirrors: 0.3 m
// and more), and a curved pane's glass leaves its plane by its bend only where it bends - over the outer kBendBand of its width, at
// its ends and past them; in its middle it lies within the pane's own bend of it (paneRect.w), as its glass does for its own pass.
static const float kFogRestBehind = 0.15f; // m

// Whether the glass at model point p, beside pane k's rectangle (q: p in the pane's coordinates), runs on past kFogRestReach - read
// kFogRestPast beyond the reach, straight out from the rectangle along its plane: the game's glass there at that point's depth. Such
// glass is a window of its own beside the pane (a bus's passenger window beside its door window, behind a pillar), not a corner
// of the pane's: the veil stopped at the reach in the middle of it, a box of condensation with straight edges (the official MAN
// Lion's Coach, session sb03, 2026-11-12). A point past the picture's edge, or hidden, cannot tell: false.
static const float kFogRestPast = 0.08f; // m
// (The pane's axes and rectangle come as values, picked in PSFogRest's unrolled loop: indexed by a register here, fxc 10.0.26100's
// optimisation did not converge.)
bool GlassRunsPastReach(float3 paneU, float3 paneV, float2 rect, float3 p, float2 q) {
    float2 way = float2(q.x > rect.x ? 1.0f : (q.x < -rect.x ? -1.0f : 0.0f), q.y > rect.y ? 1.0f : (q.y < 0.0f ? -1.0f : 0.0f));
    if (dot(way, way) < 0.5f) return false; // (beside the rectangle's face, not past an edge)
    float along = max(abs(q.x) - rect.x, 0.0f) + max(max(-q.y, q.y - rect.y), 0.0f);
    float3 out3 = normalize(paneU * way.x + paneV * way.y);
    float3 v = FromModel(p + out3 * (kFogRestReach - along + kFogRestPast));
    if (v.z <= 0.05f) return false;
    float2 uv2 = float2(0.5f + 0.5f * v.x / (v.z * FovTan().x), 0.5f - 0.5f * v.y / (v.z * FovTan().y));
    if (any(uv2 < 0.0f) || any(uv2 > 1.0f)) return false;
    float2 gi2 = g_glass.SampleLevel(g_point, uv2 * K.depthRect.xy + K.depthRect.zw, 0);
    return gi2.y > 0.0f && abs(1.0f / gi2.y - v.z) < 0.12f;
}

float4 PSFogRest(VSOut i) : SV_Target {
    float2 ndc = float2(i.uv.x * 2.0f - 1.0f, 1.0f - i.uv.y * 2.0f);
    CameraCorrection();
    float2 duv = i.uv * K.depthRect.xy + K.depthRect.zw;
    if (K.view.z < 0.5f || K.depth.w < 0.5f) discard;
    float2 gi = g_glass.SampleLevel(g_point, duv, 0);
    if (gi.y <= 0.0f || DitheredGlass(duv)) discard; // (a rubber drawn dithered over the glass takes no veil either)
    float glassZ = 1.0f / gi.y;
    // (K.fog.y 1: the harness's `override fogrest 0` - the two rules as they were before 2026-11-10, to show what they took)
    bool before = K.fog.y > 0.5f;
    if (glassZ >= kMaxCabinGlass || SceneViewDepth(g_depth.SampleLevel(g_point, duv, 0)) - glassZ < (before ? kCoverGap : kFogRestBehind)) discard;
    bool inOpening, linked;
    if (NearestPaneOr(ndc, glassZ, false, 1, inOpening, linked) >= 0 || inOpening) discard; // a pane's own pass drew it; an opening holds no glass
    float3 p = ToModel(float3(ndc.x * FovTan().x, ndc.y * FovTan().y, 1.0f) * glassZ);
    // The pane whose rectangle and plane lie nearest: its coordinates of this point, and its place in the condensation's texture.
    // (Within kFogRestReach of the rectangle along its plane; off the plane as the pane allows. Bounded by the sum of both before
    // 2026-11-12: glass curving away past a windshield's end - the Busscar 365's wraps round to its pillars - lay a few centimetres
    // along and 0.2 m off, past the sum, and kept no veil between the pane's and the door window's: a jagged gap in the condensation.)
    float bestGap = before ? kFogRestReach : 1e3f, row = -1.0f;
    float2 g = float2(0.0f, 0.0f), at = float2(0.0f, 0.0f), size = float2(1.0f, 1.0f);
    float slots = K.paneInfo.y + 0.5f;
    float3 bestU = float3(1.0f, 0.0f, 0.0f), bestV = float3(0.0f, 1.0f, 0.0f);
    float2 bestRect = float2(0.0f, 0.0f);
    bool bestCurved = false;
    [unroll] for (int k = 0; k < (int)kPaneSlotsK; ++k) {
        float2 q = PaneCoords(k, p);
        float off = dot(K.panePlane[k].xyz, p) - K.panePlane[k].w;
        // (the windshield under a pane with a depth texture: from where the game's map puts its glass)
        off = abs(k == 0 && K.paneDepth.x > 0.0f ? off - WindshieldGlassOff(q) : off);
        float along = max(abs(q.x) - K.paneRect[k].x, 0.0f) + max(max(-q.y, q.y - K.paneRect[k].y), 0.0f);
        float gap = along + off;
        float endReach = k == 0 ? EndReach() : K.paneInfo.z;
        float bend = before ? K.paneInfo.z : lerp(endReach, K.paneRect[k].w, saturate((K.paneRect[k].x - abs(q.x)) / kBendBand));
        float reach = K.paneRect[k].z > 0.5f ? bend : kFogRestFlat;
        bool take = (float)k < slots && K.fogPane[k].y > 0.5f && off < reach && along < kFogRestReach && gap < bestGap;
        bestGap = take ? gap : bestGap;
        bestU = take ? K.paneU[k].xyz : bestU;
        bestV = take ? K.paneV[k].xyz : bestV;
        bestRect = take ? K.paneRect[k].xy : bestRect;
        bestCurved = take ? K.paneRect[k].z > 0.5f : bestCurved;
        row = take ? K.fogPane[k].x : row;
        g = take ? q : g;
        // (the cells lie over the rectangle the pane is simulated on, as its own pass reads them by K.glass: the windshield's - slot 0
        // - is its pane's and the margins past it, K.simMargin)
        float2 whole = float2(2.0f * K.paneRect[k].x, K.paneRect[k].y) + (k == 0 ? float2(2.0f * K.simMargin.x, K.simMargin.y) : float2(0.0f, 0.0f));
        at = take ? float2(q.x / max(whole.x, 1e-3f) + 0.5f, q.y / max(whole.y, 1e-3f) + K.fogPane[k].z) : at;
        size = take ? whole : size;
    }
    if (row < 0.0f) discard;
    // (a curved pane's glass running on past the reach is its own end bending away - the Busscar 365's windshield wrapping round to its
    // pillar -, not another window: kept)
    if (!before && !bestCurved && GlassRunsPastReach(bestU, bestV, bestRect, p, g)) discard;
    float cells = FogCellsAt(at, row);
    float cover = FogVeil(g, cells, size);
    if (abs(K.glass.w - 16.0f) < 0.5f) return float4(cover, cells, 1.0f, 1.0f); // the Fog view: blue marks this pass's glass
    float vis = K.glass.z * cover;
    if (vis <= 0.002f) discard;
    float3 result = clamp(lerp(FogThrough(i.uv, duv, g_scene.SampleLevel(g_point, i.uv, 0).rgb, glassZ, vis), FogLight(i.uv, g), vis), 0.0f, 65000.0f);
    if (K.optics2.z > 0.5f) result = LinearToSrgb(saturate(result));
    return float4(result, 1.0f);
}

// ------------------------------------------------------------------ refraction source without the cabin
// A drop only ever shows what lies beyond its glass, but its refracted ray can land on screen beside the glass - on a
// pillar, the dashboard, the roof lining - and would pick up the dark cabin there. Pixels showing the outside (seen
// through the game's glass, or farther than the cabin) keep their colour; the others are filled from the surrounding
// outside by push-pull: a mip chain of premultiplied colour and coverage (pull), then each level fills its holes from
// the filled level above it (push). The outside looks the same; the cabin is replaced by what is around it.
static const float kCabinReach = 2.0f; // m: nearer surfaces not behind glass are the cabin

float4 PSCleanMask(VSOut i) : SV_Target {
    float2 duv = i.uv * K.depthRect.xy + K.depthRect.zw;
    float3 c = g_scene.SampleLevel(g_point, i.uv, 0).rgb;
    float2 gi = K.view.z > 0.5f ? g_glass.SampleLevel(g_point, duv, 0) : float2(0.0f, 0.0f);
    float z = K.depth.w > 0.5f ? SceneViewDepth(g_depth.SampleLevel(g_point, duv, 0)) : 1e9f;
    // Through a window the outside lies well beyond the glass (the mirrors 0.3 m and more); a gauge cover's dials sit
    // right behind theirs and are cabin.
    bool throughGlass = gi.y > 0.0f && 1.0f / gi.y < kMaxCabinGlass && z > 1.0f / gi.y + 0.15f;
    // Beyond a pane, within its rectangle: outside too, however near - a wiper blade lying a few centimetres behind the glass,
    // the Volvo FH 2021's front mirror at 1.6-1.8 m (drawn with the cabin, its windshield no game glass). Taken for cabin, they
    // were filled in with what lies around them: under the water's film and mist the blade and the mirror vanished, and showed
    // only where the water broke up - dark shards that moved with the head (the user's screenshots, 2026-11-05). The cabin -
    // dashboard, pillars, lining - lies on the eye's side of the panes.
    bool beyondPane = false;
    if (K.depth.w > 0.5f) {
        float2 ndc = float2(i.uv.x * 2.0f - 1.0f, 1.0f - i.uv.y * 2.0f);
        float3 ray = float3(ndc.x * FovTan().x, ndc.y * FovTan().y, 1.0f);
        [unroll] for (int k = 0; k < (int)kPaneSlotsK; ++k) {
            if (k >= (int)(K.paneInfo.y + 0.5f)) break;
            float rn = dot(K.panePlane[k].xyz, ray);
            if (abs(rn) < 1e-6f) continue;
            float zp = K.panePlane[k].w / rn; // view depth where the ray meets the pane's plane
            if (zp <= 0.0f || z < zp + 0.01f) continue;
            float2 q = PaneCoords(k, ray * zp);
            if (abs(q.x) <= K.paneRect[k].x + 0.02f && q.y >= -0.02f && q.y <= K.paneRect[k].y + 0.02f) beyondPane = true;
        }
    }
    float outside = throughGlass || beyondPane || z > kCabinReach ? 1.0f : 0.0f;
    return float4(min(c, 65000.0f) * outside, outside); // an infinite sample times 0 would be NaN in every mip above it
}

Texture2D<float4> g_cleanPull : register(t6);   // this level of the pull chain (premultiplied colour, coverage)
Texture2D<float4> g_cleanCoarse : register(t7); // the filled level above (unbound at the top)

float4 PSCleanPush(VSOut i) : SV_Target {
    float4 p = g_cleanPull.SampleLevel(g_point, i.uv, 0);
    float4 f = g_cleanCoarse.SampleLevel(g_linear, i.uv, 0);
    if (f.a < 0.5f) return float4(p.rgb / max(p.a, 1e-4f), 1.0f); // the top: nothing coarser to fill from
    return float4(p.rgb + (1.0f - p.a) * f.rgb, 1.0f);
}

// ------------------------------------------------------------------ the picture's lights, for the drops' sparks
// One pass a frame at half the picture's size, mipped after it (RainSystem::Impl::BuildCleanSource): the outside's pixels that
// are lamps (common/look_water.hlsli LookLampBoost: by the frame's own light, none by day) at the brightness a lamp has over the
// picture's white, nothing elsewhere. Read from the pull chain (t6: the whole chain here), where the cabin's pixels are black - a
// dashboard's screen is no lamp for the water outside.
float4 PSLights(VSOut i) : SV_Target {
    float4 p = g_cleanPull.SampleLevel(g_linear, i.uv, 1.0f);
    float4 whole = g_cleanPull.SampleLevel(g_linear, float2(0.5f, 0.5f), 16.0f);
    float frame = Luma(whole.rgb / max(whole.a, 1e-3f));
    // (a side view of a picture of several, t14 bound - the lamps' seams on: the main view's light of the whole outside, the top of
    // its cabin-free picture, which is this one's top made the same way. By its own, one view counted a lamp that the next, with the
    // road under the headlights in it, did not - the threshold rises with the frame's light - and the sparks changed at the seam.)
    [branch] if (K.viewRef.x > 0.5f && LightSeams() != 0u) {
        uint mw, mh, mLevels;
        g_mainClean.GetDimensions(0, mw, mh, mLevels);
        if (mLevels > 0u) frame = Luma(g_mainClean.SampleLevel(g_linear, float2(0.5f, 0.5f), (float)mLevels - 1.0f).rgb);
    }
    float peak = max(p.r, max(p.g, p.b));
    float3 c = p.rgb;
    float gate = 1.0f;
    // A lamp is a small bright thing (LookLampSmall, against the patch some sixteen pixels around it), and its clipped core takes
    // the hue of that patch - its halo (LookLampClipped). (K.lookG.y 0: tests, every bright pixel as it is.)
    [branch] if (LookNumber(K.lookG.y, 1.0f) > 0.5f) {
        // (round 12, the review: the patch read as four bilinear taps half a level-4 texel apart, a tent - one read of the 16-px boxes
        // made a lamp 10-20 px across pulse every 16 px it travelled, and its halos with it)
        uint pw, ph, plevels;
        g_cleanPull.GetDimensions(0, pw, ph, plevels);
        const float2 half4 = 8.0f / float2(max(pw, 1u), max(ph, 1u));
        float4 around = 0.25f * (g_cleanPull.SampleLevel(g_linear, i.uv + float2(-half4.x, -half4.y), 4.0f) +
                                 g_cleanPull.SampleLevel(g_linear, i.uv + float2(half4.x, -half4.y), 4.0f) +
                                 g_cleanPull.SampleLevel(g_linear, i.uv + float2(-half4.x, half4.y), 4.0f) +
                                 g_cleanPull.SampleLevel(g_linear, i.uv + float2(half4.x, half4.y), 4.0f));
        float3 meanC = around.rgb / max(around.a, 1e-3f);
        float meanPeak = max(meanC.r, max(meanC.g, meanC.b));
        float clip = meanPeak > 1e-4f ? LookLampClipped(min(p.r, min(p.g, p.b))) : 0.0f;
        c = lerp(c, meanC * (peak / max(meanPeak, 1e-4f)), clip);
        gate = LookLampSmall(peak, Luma(meanC));
    }
    return float4(min(c * (LookLampBoost(peak, frame) * gate), 60000.0f), 1.0f);
}

// The lights' map's next level (RainSystem::Impl::BuildCleanSource; round 12), from the level above bound at t6: the 13-tap
// downsample of stable bloom chains (four bilinear corners at one texel, a centre and eight more at two). The hardware's own mips
// (GenerateMips) average 2x2 blocks: a small lamp moving across the picture stays in one coarse texel and then jumps to the next,
// and the halos read at those levels - the film's and the fine droplets' scatter, the droplets' sparks - jumped with it ("o tal do
// efeito halo fica teleportando", the user). This kernel spreads each texel over its neighbours, so a lamp moves through the levels
// smoothly.
// (a picture of several views, K.viewRef.w: a tap past this view's left or right edge reads on in the level above of the view beside
// it, t32 / t33 - so the level's texels by the seam gather that view's lamps too, and a lamp lights the drops across the seam)
float3 LightsAboveTap(float2 uv) {
    const uint seams = LightSeams();
    float3 c;
    [branch] if ((seams & 2u) != 0u && uv.x > 1.0f) {
        c = g_lightsR.SampleLevel(g_linear, float2(uv.x - 1.0f, uv.y), 0.0f).rgb;
    } else [branch] if ((seams & 1u) != 0u && uv.x < 0.0f) {
        c = g_lightsL.SampleLevel(g_linear, float2(uv.x + 1.0f, uv.y), 0.0f).rgb;
    } else {
        c = g_cleanPull.SampleLevel(g_linear, uv, 0.0f).rgb;
    }
    return c;
}
float4 PSLightsDown(VSOut i) : SV_Target {
    uint w, h, levels;
    g_cleanPull.GetDimensions(0, w, h, levels);
    const float2 ts = 1.0f / float2(max(w, 1u), max(h, 1u));
    const float2 uv = i.uv;
    const float3 a = LightsAboveTap(uv + ts * float2(-2.0f, -2.0f));
    const float3 b = LightsAboveTap(uv + ts * float2(0.0f, -2.0f));
    const float3 c = LightsAboveTap(uv + ts * float2(2.0f, -2.0f));
    const float3 d = LightsAboveTap(uv + ts * float2(-2.0f, 0.0f));
    const float3 e = LightsAboveTap(uv);
    const float3 f = LightsAboveTap(uv + ts * float2(2.0f, 0.0f));
    const float3 g = LightsAboveTap(uv + ts * float2(-2.0f, 2.0f));
    const float3 hh = LightsAboveTap(uv + ts * float2(0.0f, 2.0f));
    const float3 k = LightsAboveTap(uv + ts * float2(2.0f, 2.0f));
    const float3 j = LightsAboveTap(uv + ts * float2(-1.0f, -1.0f));
    const float3 l = LightsAboveTap(uv + ts * float2(1.0f, -1.0f));
    const float3 m = LightsAboveTap(uv + ts * float2(-1.0f, 1.0f));
    const float3 n = LightsAboveTap(uv + ts * float2(1.0f, 1.0f));
    const float3 sum = e * 0.125f + (a + c + g + k) * 0.03125f + (b + d + f + hh) * 0.0625f + (j + l + m + n) * 0.125f;
    return float4(sum, 1.0f);
}

// ------------------------------------------------------------------ road dust on the windshield and the washer
// A pass of its own over the finished picture, blended by its alpha (src/simulation/glass_dirt.h; the plugin's [Dirt] settings).
float DirtHash(int2 c, uint salt) { return rr_unorm(rr_hash3((uint)c.x, (uint)c.y, salt)); }

float DirtNoise(float2 q) {
    const float2 c = floor(q);
    float2 f = q - c;
    f = f * f * (3.0f - 2.0f * f);
    const int2 i = int2(c);
    return lerp(lerp(DirtHash(i, 11u), DirtHash(i + int2(1, 0), 11u), f.x), lerp(DirtHash(i + int2(0, 1), 11u), DirtHash(i + int2(1, 1), 11u), f.x), f.y);
}

void DirtOver(inout float3 colour, inout float alpha, float3 c, float a) {
    colour = colour * (1.0f - a) + c * a;
    alpha = alpha * (1.0f - a) + a;
}

// How much of the line from the knock along angle `a`, `len` metres long, covers point d (from the knock); `wander`: its bends.
float CrackRay(float2 d, float a, float len, float wander, float px, uint salt) {
    const float2 dir = float2(cos(a), sin(a));
    const float along = dot(d, dir);
    if (along < 0.0f || along > len) return 0.0f;
    const float bend = (DirtNoise(float2(along * 22.0f, (float)salt * 3.7f)) - 0.5f) * wander * saturate(along / 0.04f);
    const float off = abs(dot(d, float2(-dir.y, dir.x)) - bend);
    const float fade = 1.0f - 0.6f * along / len;
    return saturate((max(0.0008f, 0.55f * px) - off) / px + 0.5f) * fade;
}

// The crack's lines and the chip at their centre, at d from the knock: long rays with side branches, broken rings between
// them (the spider's web) and the crushed glass at the centre.
float CrackCover(float2 d, float px, uint seed) {
    const uint shape = seed % 4u; // 0 a chip with one long crack, 1 a star, 2 a spider's web, 3 a long crack alone
    float cover = 0.0f;
    const float len = length(d);
    const uint legs = shape == 1u ? 9u : (shape == 2u ? 11u : (shape == 3u ? 2u : 5u));
    [loop] for (uint k = 0u; k < legs; ++k) {
        const int2 c = int2((int)k, (int)seed);
        const float a = (float)k * 6.2832f / (float)legs + 0.9f * DirtHash(c, 71u);
        float reach = 0.007f + 0.028f * DirtHash(c, 73u) * DirtHash(c, 74u);
        if (shape == 1u) reach = 0.020f + 0.060f * DirtHash(c, 73u);
        if (shape == 2u) reach = 0.030f + 0.050f * DirtHash(c, 73u);
        cover = max(cover, 0.75f * CrackRay(d, a, reach, 0.006f, px, k + seed));
    }
    if (shape == 0u || shape == 3u) {
        const float side = DirtHash(int2((int)seed, 5), 75u) < 0.5f ? 0.0f : 3.14159f;
        const float tilt = -0.12f - 0.30f * DirtHash(int2((int)seed, 2), 79u);
        cover = max(cover, 0.85f * CrackRay(d, side + tilt, shape == 3u ? 0.42f : 0.22f, 0.022f, px, seed + 17u));
        if (shape == 3u) cover = max(cover, 0.70f * CrackRay(d, side + 3.14159f - tilt * 0.4f, 0.13f, 0.018f, px, seed + 29u));
    }
    const float turn = atan2(d.y, d.x + 1e-6f);
    const uint rings = shape == 2u ? 3u : 1u;
    [loop] for (uint r = 0u; r < rings; ++r) {
        const float ring = (0.0062f + 0.0150f * (float)r) * (1.0f + 0.45f * DirtNoise(float2(turn * 2.2f + 8.0f, (float)(seed + r))));
        cover = max(cover, 0.45f * saturate((0.8f * px - abs(len - ring)) / px + 0.5f) * saturate(DirtNoise(float2(turn * 3.1f + 20.0f, (float)(seed + r))) * 2.0f - 0.4f));
    }
    cover = max(cover, 0.22f * saturate((0.008f - len) / px + 0.5f) * DirtNoise(d * 700.0f));
    const float pit = saturate((0.0024f * (0.6f + DirtNoise(float2(turn * 4.0f + 9.0f, 0.5f))) - len) / px + 0.5f);
    return max(cover, pit * 0.9f);
}

// Rain's own cleaning: the dust thins little by little all over the glass, in soft uneven patches (no columns or stripes).
float RainThin(float2 g, float amount) {
    if (amount <= 0.0f) return 0.0f;
    const float patch_ = 0.6f * DirtNoise(g * 4.0f + 7.0f) + 0.4f * DirtNoise(g * 15.0f + 3.0f);
    return saturate(amount * (0.5f + patch_));
}

// The side windows' dust: the windshield's veil and specks, a little lighter; no blade ever takes it off them.
float4 SideDirt(float2 g, float2 uv, float z) {
    const float px = max(z * 2.0f * FovTan().y * K.screen.w, 1e-5f);
    const float light = Luma(g_clean.SampleLevel(g_linear, uv, 7.0f).rgb) + 0.015f;
    float3 colour = float3(0.0f, 0.0f, 0.0f);
    float alpha = 0.0f;
    const float level = K.dirt0.x * (1.0f - 0.85f * RainThin(g, K.dirt0.w));
    const float veil = 0.65f * DirtNoise(g * 7.0f + 31.0f) + 0.35f * DirtNoise(g * 29.0f + 5.0f);
    DirtOver(colour, alpha, float3(0.95f, 0.82f, 0.60f) * light, saturate(level * (0.07f + 0.19f * veil)));
    const float cell = 0.04f;
    const int2 c = int2(floor(g / cell));
    if (DirtHash(c, 311u) < level * 0.22f) {
        const float2 at = (float2(c) + 0.25f + 0.5f * float2(DirtHash(c, 313u), DirtHash(c, 317u))) * cell;
        const float r = 0.0035f * (0.5f + DirtHash(c, 331u));
        const float seen = max(r, 1.5f * px);
        DirtOver(colour, alpha, float3(0.42f, 0.34f, 0.22f) * light, 0.30f * saturate((seen - length(g - at)) / px + 0.5f) * (r * r) / (seen * seen));
    }
    if (alpha > 0.0f) {
        const float strong = min(alpha * max(K.dirt1.z, 1.0f), 0.82f);
        colour *= strong / alpha;
        alpha = strong;
    }
    return float4(colour / max(alpha, 1e-4f), alpha);
}

float4 PSDirt(VSOut i) : SV_Target {
    const float2 ndc = float2(i.uv.x * 2.0f - 1.0f, 1.0f - i.uv.y * 2.0f);
    CameraCorrection();
    ReadWindowNow();
    const float2 duv = i.uv * K.depthRect.xy + K.depthRect.zw;
    float2 g = float2(0.0f, 0.0f);
    float z = 0.0f;
    if (K.view.z > 0.5f && K.view.w > -0.5f) {
        // the game's own glass: this pixel's glass, the windshield's
        const float2 gi = g_glass.SampleLevel(g_point, duv, 0);
        z = gi.y > 0.0f ? 1.0f / gi.y : 1e9f;
        if (!(z < kMaxCabinGlass) || DitheredGlass(duv)) discard;
        if (K.view.w > 0.5f) {
            const int pane = NearestPane(ndc, z, CoverGlass(duv, z), 1);
            if (pane == 1 || pane == 2) {
                if (K.birds.w < 0.5f) discard;
                return SideDirt(PaneCoords(pane, ToModel(float3(ndc.x * FovTan().x, ndc.y * FovTan().y, 1.0f) * z)), i.uv, z);
            }
            if (pane < 0) {
                const float3 pe = ToModel(float3(ndc.x * FovTan().x, ndc.y * FovTan().y, 1.0f) * z);
                const float2 qe = PaneCoords(0, pe);
                if (abs(qe.x) > K.paneRect[0].x + 0.30f || qe.y < -0.05f || qe.y > K.paneRect[0].y + 0.25f) discard;
            }
            if (BeyondWindshieldFrame(i.uv, ndc, z)) discard;
        }
        const float3 p = ToModel(float3(ndc.x * FovTan().x, ndc.y * FovTan().y, 1.0f) * z);
        g = float2(dot(p, K.paneU[0].xyz) - K.paneU[0].w, dot(p, K.paneV[0].xyz) - K.paneV[0].w);
    } else {
        g = RayOnPane(ndc, z);
        if (z <= 0.0f || abs(g.x) > 0.5f * K.glass.x + 0.15f || g.y < 0.0f || g.y > K.glass.y) discard;
        if (K.depth.w > 0.5f && SceneViewDepth(g_depth.SampleLevel(g_point, duv, 0)) < z) discard;
    }

    // When a blade last wiped here: the record, widened by some centimetres so the cleared area is the whole blade's reach.
    uint fw, fh;
    g_wipe.GetDimensions(fw, fh);
    const float now = K.proj.w;
    // The record is read over a small disc around g (a spiral of taps): the share of it a blade has passed since the washer was
    // pressed says how clean this point is. That gives the cleaned area a smooth, soft edge the width of the blade's rubber,
    // where the record's own texels (or a few taps far apart) showed it as a staircase.
    float since = 1e9f, covHere = 0.0f;
    const float washAt = K.dirt0.z;
    if (fw > 0u) {
        const float2 field = float2((float)fw, (float)fh);
        const float2 ragged = (float2(DirtNoise(g * 90.0f), DirtNoise(g * 90.0f + 17.0f)) - 0.5f) * 0.008f; // (dust comes off unevenly)
        [loop] for (uint tap = 0u; tap < 32u; ++tap) {
            const float turn = 2.39996323f * (float)tap;
            const float2 at = g + ragged + 0.095f * sqrt(((float)tap + 0.5f) / 32.0f) * float2(cos(turn), sin(turn));
            const float s = SinceWipe(at, field);
            since = min(since, s);
            if (now - s >= K.dirt1.x) covHere += 1.0f / 32.0f;
        }
    }
    const float wiped = now - since;
    const float swept = smoothstep(0.03f, 0.45f, covHere);
    // The arcs the blades drag along: polar coordinates about a pivot below the glass's foot.
    const float2 pivot = g.x > K.birdWash.x + 0.05f ? K.birdWash.xy : K.washBugs.xy;
    const float2 fromPivot = g - pivot;
    const float radius = length(fromPivot);
    const float bearing = atan2(fromPivot.y, fromPivot.x);
    // Part of the way, what is left shows the rubber's scrape marks: thin arcs, some cleaner than others.
    const float scrape = 0.45f + 1.1f * DirtNoise(float2(radius * 190.0f, bearing * 2.5f)) * (0.55f + 0.9f * DirtNoise(float2(radius * 47.0f, bearing * 1.2f)));
    const float gone = saturate(K.dirt0.y / max(K.dirt0.x, 1e-3f));
    const float taken = swept * saturate(gone * lerp(scrape, 1.0f, gone * gone));
    float level = K.dirt0.x * (1.0f - taken) * (1.0f - 0.85f * RainThin(g, K.dirt0.w));
    // (the thin line of dust the rubber leaves along the edge of what it cleaned)
    const float ridge = 4.0f * swept * (1.0f - swept) * gone;
    level = saturate(level);

    const float px = max(z * 2.0f * FovTan().y * K.screen.w, 1e-5f); // m of glass a pixel spans
    const float3 around = g_clean.SampleLevel(g_linear, i.uv, 7.0f).rgb;
    const float light = Luma(around) + 0.015f;
    float3 colour = float3(0.0f, 0.0f, 0.0f);
    float alpha = 0.0f;

    // The dust: an uneven veil, thicker towards the glass's foot, and specks; dirt1.z: how strong it shows.
    const float veil = 0.65f * DirtNoise(g * 7.0f) + 0.35f * DirtNoise(g * 29.0f);
    const float foot = lerp(1.35f, 0.75f, saturate(g.y / max(K.glass.y, 0.1f)));
    DirtOver(colour, alpha, float3(0.95f, 0.82f, 0.60f) * light, saturate(level * (0.07f + 0.19f * veil) * foot));
    DirtOver(colour, alpha, float3(0.80f, 0.68f, 0.48f) * light, saturate(0.09f * ridge * K.dirt0.x));
    [loop] for (uint layer = 0u; layer < 2u; ++layer) {
        const float cell = layer == 0u ? 0.034f : 0.085f;
        const float2 q = g / cell;
        const int2 c = int2(floor(q));
        if (DirtHash(c, 23u + layer) < level * (layer == 0u ? 0.30f : 0.14f) * foot) {
            const float2 at = (float2(c) + 0.25f + 0.5f * float2(DirtHash(c, 31u + layer), DirtHash(c, 37u + layer))) * cell;
            const float r = (layer == 0u ? 0.0030f : 0.0065f) * (0.5f + DirtHash(c, 41u + layer));
            const float seen = max(r, 1.5f * px);
            const float cover = saturate((seen - length(g - at)) / px + 0.5f) * (r * r) / (seen * seen);
            DirtOver(colour, alpha, float3(0.42f, 0.34f, 0.22f) * light, 0.34f * cover);
        }
    }
    if (alpha > 0.0f) {
        const float strong = min(alpha * max(K.dirt1.z, 1.0f), 0.82f);
        colour *= strong / alpha;
        alpha = strong;
    }

    // Insects stuck at speed: a squashed middle with dark bits of body, splash around it and the film the wind drags up the
    // glass. Each washing takes a part of them off and spreads the rest along the blades' way.
    {
        const float cell = 0.11f;
        const float2 q = g / cell;
        const int2 home = int2(floor(q));
        const uint seed = (uint)K.washBugs.z * 131u;
        const float shine = saturate(light * 3.5f + 0.12f);
        [loop] for (uint n = 0u; n < 9u; ++n) {
            const int2 c = home + int2(int(n % 3u), int(n / 3u)) - 1;
            const float pick = DirtHash(c, 61u + seed) / 0.24f;
            if (pick >= K.dirt1.w) continue;
            const float off = swept * K.dirt2.x;
            const float smear = swept * K.dirt2.z;
            if (off >= 0.999f && smear <= 0.001f) continue;
            const float2 at = (float2(c) + 0.3f + 0.4f * float2(DirtHash(c, 63u + seed), DirtHash(c, 67u + seed))) * cell;
            const float size = DirtHash(c, 65u + seed);
            const float own = DirtHash(c, 66u + seed);
            const float R = size < 0.18f ? 0.012f + 0.006f * own : (size < 0.5f ? 0.0065f + 0.0035f * own : 0.0022f + 0.0022f * own);
            const float2 d = g - at;
            // what the dry blade dragged along its arc: it leaves the glass dirtier than the insect alone did
            float dragged = 0.0f;
            if (smear > 0.001f) {
                const float2 a = at - pivot;
                const float dr = radius - length(a);
                const float along = (bearing - atan2(a.y, a.x)) * radius;
                const float reach = R * (3.0f + 14.0f * smear);
                if (abs(dr) < 2.0f * R && abs(along) < reach) {
                    const float lines = saturate(DirtNoise(float2(dr / (0.20f * R) + 60.0f * DirtHash(c, 72u + seed), along * 14.0f)) * 1.9f - 0.30f);
                    dragged = smear * saturate((1.0f - abs(dr) / (1.7f * R)) * 1.8f) * saturate(1.0f - abs(along) / reach) * (0.35f + 0.65f * lines);
                }
            }
            if (dragged <= 0.001f && (abs(d.x) > 7.0f * R || d.y > 6.0f * R || d.y < -3.0f * R || off >= 0.999f)) continue;
            const float kind = DirtHash(c, 68u + seed);
            const float3 tint = kind < 0.28f ? float3(0.42f, 0.36f, 0.04f) : (kind < 0.50f ? float3(0.30f, 0.38f, 0.05f)
                : (kind < 0.62f ? float3(0.45f, 0.47f, 0.30f) : (kind < 0.76f ? float3(0.36f, 0.20f, 0.03f) : float3(0.20f, 0.035f, 0.022f))));
            const float3 goo = tint * shine;
            const float left = saturate(1.0f - off);
            const float direct = pow(left, 1.6f) * (1.0f - 0.45f * smear);
            const float grain = 0.35f + 0.9f * DirtNoise(g * 620.0f) + 0.5f * (DirtNoise(g * 170.0f) - 0.5f);

            // the film and streaks dragged up and outwards
            const float lean = (at.x / max(K.glass.x, 0.1f)) * 0.9f + (DirtHash(c, 69u + seed) - 0.5f) * 0.3f;
            const float2 dir = float2(sin(lean), cos(lean));
            const float along = dot(d, dir);
            const float across = dot(d, float2(dir.y, -dir.x));
            const float L = R * (2.2f + 2.8f * DirtHash(c, 70u + seed));
            const float k = along / L;
            float tail = 0.0f;
            if (k > 0.0f && k < 1.0f) {
                const float wide = R * 0.85f * pow(saturate(1.0f - k), 0.8f) + 0.0004f;
                const float film = saturate((wide - abs(across)) / max(0.35f * R, px) + 0.5f);
                const float streak = saturate(DirtNoise(float2(across / (0.22f * R) + 40.0f * own, k * 2.0f)) * 2.6f - 1.25f)
                    * step(0.45f * k, DirtNoise(float2(k * 9.0f, own * 31.0f + across * 90.0f)));
                tail = film * (0.34f * left + 0.55f * streak);
            }
            DirtOver(colour, alpha, goo, saturate(tail * grain * direct));

            // the squashed middle, its arms and the specks around it
            const float len = length(float2(d.x, d.y / 0.72f));
            const float turn = atan2(d.y, d.x + 1e-6f);
            const float blob = R * (0.50f + 0.95f * DirtNoise(float2(turn * 2.6f + 9.0f, own * 40.0f)));
            float splat = saturate((blob - len) / max(px, 0.0006f) + 0.5f);
            const float ray = DirtNoise(float2(turn * 9.0f + 20.0f, own * 17.0f));
            if (ray > 0.68f) splat = max(splat, 0.8f * saturate((R * (1.0f + 2.4f * (ray - 0.68f) * 3.0f) - len) / max(px, 0.0006f) + 0.5f));
            const float2 speckCell = g / max(0.34f * R, 1.6f * px);
            const int2 sc = int2(floor(speckCell));
            if (len > R && len < 2.4f * R && DirtHash(sc, 77u + seed) > 0.86f)
                splat = max(splat, saturate((0.3f - length(frac(speckCell) - 0.5f)) * 5.0f));
            DirtOver(colour, alpha, goo, saturate(0.85f * splat * grain * direct));

            // bits of the body
            float body = 0.0f;
            [loop] for (uint b = 0u; b < 4u; ++b) {
                const float2 bit = dir * R * (DirtHash(c, 81u + b + seed) * 1.0f - 0.3f) + float2(dir.y, -dir.x) * R * (DirtHash(c, 91u + b + seed) - 0.5f) * 0.8f;
                const float r = R * (0.10f + 0.18f * DirtHash(c, 101u + b + seed));
                body = max(body, saturate((r * (0.6f + 0.8f * DirtNoise(g * 700.0f)) - length(d - bit)) / max(px, 0.0004f) + 0.5f));
            }
            DirtOver(colour, alpha, float3(0.010f, 0.007f, 0.003f), 0.90f * body * direct);
            DirtOver(colour, alpha, goo * 0.85f, saturate(0.70f * dragged));
        }
    }

    // Bird droppings, as they look on a real windshield: a thick uneven white mass with chalky and greenish-grey parts, dark
    // clumps off the middle, a thin half-dried film around it, drops thrown ahead of it and a run with a bead at its end.
    // Water takes them off little by little; a dry blade drags them along its arc.
    if (K.birds.x > 0.02f) {
        const float cell = 0.30f;
        const int2 home = int2(floor(g / cell));
        const uint seed = (uint)K.birdWash.z * 173u;
        const float off = swept * K.birds.y;
        const float smear = swept * K.birds.z;
        const float left = saturate(1.0f - off);
        const float shine = saturate(light * 2.0f + 0.14f);
        [loop] for (uint n = 0u; n < 9u; ++n) {
            const int2 c = home + int2(int(n % 3u), int(n / 3u)) - 1;
            const float pick = DirtHash(c, 401u + seed) / 0.22f;
            if (pick >= K.birds.x) continue;
            const float2 at = (float2(c) + 0.3f + 0.4f * float2(DirtHash(c, 403u + seed), DirtHash(c, 409u + seed))) * cell;
            const float own = DirtHash(c, 419u + seed);
            const float R = 0.010f + 0.013f * DirtHash(c, 421u + seed);
            const float2 raw = g - at;
            float dragged = 0.0f;
            if (smear > 0.001f) {
                const float2 a = at - pivot;
                const float dr = radius - length(a);
                const float along = (bearing - atan2(a.y, a.x)) * radius;
                const float reach = R * (3.0f + 9.0f * smear);
                if (abs(dr) < 1.6f * R && abs(along) < reach) {
                    const float lines = saturate(DirtNoise(float2(dr / (0.17f * R) + 30.0f * own, along * 18.0f)) * 1.9f - 0.30f);
                    dragged = smear * saturate((1.0f - abs(dr) / (1.4f * R)) * 1.8f) * saturate(1.0f - abs(along) / reach) * (0.3f + 0.7f * lines);
                }
            }
            DirtOver(colour, alpha, float3(0.70f, 0.71f, 0.64f) * shine, saturate(0.75f * dragged * (0.3f + 0.7f * left)));
            if (left <= 0.0f || abs(raw.x) > 5.0f * R || raw.y > 5.0f * R || raw.y < -10.0f * R) continue;
            // the outline, bent twice over: no circle and no star
            const float2 bent = raw + R * float2(DirtNoise(raw / (0.55f * R) + own * 37.0f) - 0.5f, DirtNoise(raw / (0.55f * R) + own * 71.0f) - 0.5f) * 1.1f +
                                R * float2(DirtNoise(raw / (0.17f * R) + 3.0f) - 0.5f, DirtNoise(raw / (0.17f * R) + 9.0f) - 0.5f) * 0.35f;
            const float turnOwn = (own - 0.5f) * 2.0f;
            const float2 d = float2(bent.x * cos(turnOwn) + bent.y * sin(turnOwn), -bent.x * sin(turnOwn) + bent.y * cos(turnOwn));
            const float len = length(float2(d.x * 1.15f, d.y * 0.85f));
            const float soft = max(px, 0.0009f);
            const float film = saturate((1.45f * R - len) / (0.45f * R));
            const float mass = saturate((0.90f * R - len) / soft + 0.5f);
            const float thickness = saturate((0.90f * R - len) / (0.7f * R));
            const float mottle = DirtNoise(raw / (0.20f * R) + own * 11.0f);
            const float fine = DirtNoise(raw * 900.0f);
            float3 body = lerp(float3(0.52f, 0.54f, 0.44f), float3(0.90f, 0.89f, 0.83f), saturate(mottle * 1.7f - 0.35f));
            body *= 0.86f + 0.28f * fine;
            // lit from above: the upper side of the heap catches light, the lower side is in its own shade
            body *= 1.0f + 0.22f * clamp(d.y / R, -1.0f, 1.0f) * (1.0f - thickness);
            DirtOver(colour, alpha, float3(0.63f, 0.64f, 0.55f) * shine, saturate(0.42f * film * (0.5f + fine) * left));
            DirtOver(colour, alpha, body * shine, saturate(mass * (0.72f + 0.26f * thickness) * left));
            const float clump = saturate((DirtNoise((raw - float2(0.12f, -0.18f) * R) / (0.27f * R) + own * 23.0f) - 0.52f) * 5.0f) *
                                saturate((0.62f * R - length(raw - float2(0.10f, -0.15f) * R)) / (0.3f * R));
            DirtOver(colour, alpha, float3(0.11f, 0.12f, 0.055f) * saturate(light * 3.0f + 0.2f) * (0.7f + 0.8f * fine), saturate(0.90f * clump * left));
            DirtOver(colour, alpha, float3(1.0f, 1.0f, 0.97f) * shine, saturate(0.45f * mass * saturate(mottle * 4.0f - 2.6f) * saturate(d.y / R + 0.3f) * left));
            // drops thrown around it, drawn out away from the middle
            [loop] for (uint k = 0u; k < 6u; ++k) {
                const float a = 6.2831853f * DirtHash(c, 431u + k + seed);
                const float2 way = float2(cos(a), sin(a));
                const float2 e = raw - way * R * (1.5f + 1.7f * DirtHash(c, 441u + k + seed));
                const float2 q = float2(dot(e, way) * 0.55f, dot(e, float2(-way.y, way.x)));
                const float r = R * (0.05f + 0.11f * DirtHash(c, 451u + k + seed));
                DirtOver(colour, alpha, body * shine, saturate((r - length(q)) / soft + 0.5f) * 0.85f * left);
            }
            const float runLen = R * (2.5f + 5.0f * own);
            const float down = -raw.y / runLen;
            if (down > 0.0f && down < 1.0f) {
                const float x = raw.x - (DirtNoise(float2(raw.y * 80.0f, own * 7.0f)) - 0.5f) * 0.55f * R;
                const float wide = R * (0.22f - 0.15f * down);
                const float thread = saturate((wide - abs(x)) / soft + 0.5f);
                const float bead = saturate((R * 0.17f - length(float2(x, (down - 0.96f) * runLen * 0.8f))) / soft + 0.5f);
                DirtOver(colour, alpha, float3(0.68f, 0.69f, 0.60f) * shine * (0.85f + 0.3f * fine), saturate(max(0.62f * thread, 0.9f * bead) * left));
            }
        }
    }

    // The washer (from the glass's foot or from the blades): a fine spray that wets the glass, water the blades push along and
    // water running down the glass's sides. A blade takes the water off; while the spray still squirts, it wets again behind it.
    if (washAt >= 0.0f && now - washAt < 9.0f) {
        const float t = now - washAt;
        const bool fromBlades = K.dirt1.y > 0.5f;
        const float speed = 2.2f; // m/s up the glass
        const float top = K.dirt1.y > 0.5f ? 0.94f * K.glass.y : 0.52f * K.glass.y;
        const float spread = 0.62f;
        const float landed = washAt + max(g.y, 0.0f) / speed;
        const bool spraying = t < 1.25f + max(g.y, 0.0f) / speed;

        // the blades: the spray they squirt ahead, and the water they push
        float spray = 0.0f;
        float grain = 0.0f;
        float push = 0.0f;
        const uint blades = (uint)(K.dirt2.w + 0.5f);
        [loop] for (uint b = 0u; b < blades && b < 4u; ++b) {
            const float2 p0 = K.washBlade[b].xy;
            const float2 axis = K.washBlade[b].zw - p0;
            const float len = length(axis);
            const float way = K.washWay[b];
            if (len < 0.05f || way == 0.0f) continue;
            const float2 dir = axis / len;
            const float2 ahead = float2(-dir.y, dir.x) * way;
            const float r = dot(g - p0, dir);
            const float side = dot(g - p0, ahead);
            if (side < -0.01f || side > 0.32f || r < -0.20f || r > len + 0.20f) continue;
            if (t < 3.6f) {
                const float lumps = DirtNoise(float2(r * 45.0f, (float)b * 7.0f + t * 3.0f));
                const float ridge = saturate(1.0f - abs(side - 0.016f) / (0.006f + 0.014f * lumps)) * saturate(r / 0.03f) * saturate((len - r) / 0.03f);
                push = max(push, ridge * saturate((3.6f - t) / 0.8f));
            }
            if (fromBlades && t < 2.4f && side > 0.0f) {
                [loop] for (uint n = 0u; n < 4u; ++n) {
                    const float at = len * (0.15f + 0.245f * (float)n);
                    const float half_ = 0.012f + 0.60f * side;
                    const float u = (r - at) / half_;
                    const float edge = saturate(1.0f - u * u) * saturate(side / 0.02f) * saturate(1.0f - side / 0.30f);
                    if (edge <= 0.0f) continue;
                    const float2 flow = float2(u * 6.0f + 3.0f * (float)n + 11.0f * (float)b, (side - speed * t) * 22.0f);
                    spray = max(spray, edge * (0.45f + 1.7f * DirtNoise(flow) * DirtNoise(flow * 2.7f)));
                    const float2 q = float2(u * 14.0f, (side - 0.5f * speed * t) * 90.0f);
                    const int2 c = int2(floor(q));
                    if (DirtHash(c, 53u + n) < 0.30f) grain = max(grain, edge * saturate(1.0f - 2.2f * length(frac(q) - 0.5f)));
                }
            }
        }
        if (fromBlades) spray *= saturate((2.4f - t) / 0.3f);

        // where the jet from the foot reaches, and what of it is on the glass now
        float cover = 0.0f;
        [loop] for (uint n = 0u; n < 2u; ++n) {
            const float nx = (n == 0u ? -0.22f : 0.22f) * K.glass.x;
            const float u = (g.x - nx) / (0.008f + spread * max(g.y, 0.0f));
            // (narrow while it climbs, opening into a fan from a third of the way up)
            const float wide = 0.010f + spread * max(g.y - 0.30f * K.glass.y, 0.0f);
            const float v = (g.x - nx) / wide;
            cover = max(cover, saturate((1.0f - v * v) * 1.8f) * saturate((top - g.y) / 0.12f) * saturate(g.y / 0.05f));
        }
        // the two thin streams of each nozzle, climbing and breaking into drops and foam where they open
        float stream = 0.0f, foam = 0.0f;
        if (!fromBlades && t < 1.5f) {
            const float front = min(speed * 1.6f * t, 0.46f * K.glass.y);
            const float tail = max(speed * 1.6f * (t - 1.15f), 0.0f);
            if (g.y < front && g.y > tail) {
                [loop] for (uint n = 0u; n < 4u; ++n) {
                    const float nx = (n < 2u ? -0.22f : 0.22f) * K.glass.x;
                    const float side = (n & 1u) != 0u ? 1.0f : -1.0f;
                    const float wob = (DirtNoise(float2(g.y * 30.0f - t * 40.0f, (float)n * 9.0f)) - 0.5f) * 0.006f;
                    const float x = nx + side * (0.006f + 0.10f * g.y * g.y / max(K.glass.y, 0.1f) * 1.6f) + wob;
                    const float wide = 0.0007f + 0.0024f * saturate(g.y / (0.62f * K.glass.y));
                    const float body = saturate((wide - abs(g.x - x)) / max(px, 0.0006f) + 0.5f);
                    const float broken = saturate(DirtNoise(float2(g.y * 70.0f - t * 130.0f, (float)n * 3.0f + g.x * 120.0f)) * 1.9f - 0.25f);
                    stream = max(stream, body * lerp(1.0f, broken, saturate(g.y / (0.35f * K.glass.y))));
                    const float2 away = float2((g.x - x) / (0.045f), (g.y - front) / 0.05f);
                    if (DirtNoise(g * 420.0f + t * 9.0f) > 0.80f) foam = max(foam, saturate(1.0f - dot(away, away)));
                }
            }
        }
        float wet = 0.0f;
        if (fromBlades) {
            if (wiped >= washAt && wiped < washAt + 2.6f) wet = saturate(1.0f - since / 1.6f) * saturate(since / 0.05f);
            wet = max(wet, saturate(spray * 1.6f));
        } else {
            float holds = 1.0f;
            if (wiped > landed + 0.05f) holds = spraying ? saturate((since - 0.12f) / 0.3f) : saturate(1.0f - since / 0.9f) * saturate(since / 0.05f) * 0.7f;
            wet = saturate(cover * (0.55f + 0.9f * DirtNoise(g * 9.0f))) * saturate((now - landed) / 0.25f) * holds *
                  saturate(1.0f - (now - landed - 5.0f) / 2.0f);
        }
        wet = max(wet, push);
        if (stream + foam > 0.01f) {
            const float power = saturate(K.washBugs.w) * saturate((1.5f - t) / 0.3f);
            DirtOver(colour, alpha, float3(0.85f, 0.92f, 1.0f) * saturate(light * 1.6f + 0.30f), saturate(0.45f * stream * power + 0.16f * foam * power));
        }
        // the wet glass itself: barely there (a faint softening, no warping and no white patches - the water is seen in its drops),
        // and the thin ridge the blades push along
        if (wet > 0.01f) {
            const float3 soft = g_scene.SampleLevel(g_linear, i.uv, 1.5f).rgb;
            DirtOver(colour, alpha, soft + light * 0.05f, 0.22f * saturate(wet));
            DirtOver(colour, alpha, soft * 1.05f + light * 0.35f, 0.35f * push);
        }

        // drops held on the wet glass: small ones stay, the larger creep down
        const float holding = fromBlades ? wet : cover;
        if (holding > 0.05f) {
            [loop] for (uint layer = 0u; layer < 2u; ++layer) {
                const float cell = layer == 0u ? 0.016f : 0.034f;
                const float slide = layer == 0u ? 0.0f : 0.03f * max(t - 0.7f, 0.0f);
                const float2 q = float2(g.x, g.y + slide) / cell;
                const int2 c = int2(floor(q));
                if (DirtHash(c, 101u + layer) >= (layer == 0u ? (fromBlades ? 0.55f : 0.42f) : (fromBlades ? 0.30f : 0.22f)) * saturate(holding)) continue;
                const float2 at = (float2(c) + 0.3f + 0.4f * float2(DirtHash(c, 103u + layer), DirtHash(c, 107u + layer))) * cell;
                const float born = washAt + max(at.y - slide, 0.0f) / speed + 0.4f * DirtHash(c, 109u + layer);
                const float life = saturate((now - born) / 0.15f) * saturate(born + 5.0f - now);
                if (life <= 0.0f || (!fromBlades && wiped > born)) continue;
                const float r = (layer == 0u ? 0.0012f : 0.0023f) * (0.55f + 0.9f * DirtHash(c, 113u + layer));
                const float seen = max(r, 1.2f * px);
                const float2 d = (float2(g.x, g.y + slide) - at) / seen;
                const float dist = length(d);
                const float body = saturate((1.0f - dist) * seen / px + 0.5f);
                if (body <= 0.0f) continue;
                const float2 lensUv = i.uv + float2(-d.x, d.y) * (seen / px) * 4.0f * K.screen.zw;
                const float3 lens = g_scene.SampleLevel(g_linear, lensUv, 0.0f).rgb;
                DirtOver(colour, alpha, lens * (1.05f - 0.55f * saturate((dist - 0.55f) / 0.45f)) + light * 0.10f, 0.95f * body * life);
                DirtOver(colour, alpha, float3(1.0f, 1.0f, 1.0f) * (light * 2.0f + 0.35f), 0.75f * body * life * saturate(1.0f - length(d - float2(-0.3f, 0.4f)) / 0.42f));
            }
        }

        // from the foot: the larger drops land, hang a moment and run down, leaving a thread behind
        if (!fromBlades) {
            const float cell = 0.034f;
            const int column = (int)floor(g.x / cell);
            [loop] for (uint k = 0u; k < 5u; ++k) {
                const int2 c = int2(column, (int)k);
                const float x0 = ((float)column + 0.3f + 0.4f * DirtHash(c, 151u)) * cell;
                const float y0 = top * ((float)k + DirtHash(c, 153u)) / 5.0f;
                float inJet = 0.0f;
                [loop] for (uint n = 0u; n < 2u; ++n) {
                    const float nx = (n == 0u ? -0.22f : 0.22f) * K.glass.x;
                    const float u = (x0 - nx) / (0.008f + spread * y0);
                    inJet = max(inJet, saturate(1.0f - u * u));
                }
                if (inJet < 0.15f || DirtHash(c, 155u) > 0.75f) continue;
                const float born = washAt + y0 / speed + 0.6f * DirtHash(c, 157u);
                if (now < born || now > born + 3.5f || wiped > born) continue;
                const float tau = max(now - born - 0.15f - 0.7f * DirtHash(c, 159u), 0.0f);
                const float head = y0 - min(0.115f * tau * tau, 0.31f * tau);
                const float r = max(0.0027f + 0.0022f * DirtHash(c, 161u), 1.3f * px);
                if (g.y < head - 1.5f * r || g.y > y0 + r) continue;
                const float x = x0 + (tau > 0.0f ? 0.005f * sin(g.y * 25.0f + 6.0f * DirtHash(c, 163u)) : 0.0f);
                const float life = saturate((now - born) / 0.12f) * saturate(born + 3.5f - now);
                const float2 d = float2(g.x - x, (g.y - head) * (tau > 0.0f ? 0.75f : 1.0f)) / r;
                const float dist = length(d);
                const float body = saturate((1.0f - dist) * r / px + 0.5f);
                const float trail = tau > 0.0f && g.y > head && g.y < y0
                                        ? saturate(1.0f - abs(g.x - x) / (0.4f * r)) * saturate(1.0f - (g.y - head) / 0.16f)
                                        : 0.0f;
                const float water = max(body, 0.40f * trail) * life;
                if (water <= 0.0f) continue;
                const float2 lensUv = i.uv + float2(-d.x, d.y * body) * (r / px) * 4.0f * K.screen.zw;
                const float3 lens = g_scene.SampleLevel(g_linear, lensUv, 0.0f).rgb;
                DirtOver(colour, alpha, lens * (1.05f - 0.5f * body * saturate((dist - 0.55f) / 0.45f)) + light * 0.10f, saturate(0.95f * water));
                DirtOver(colour, alpha, float3(1.0f, 1.0f, 1.0f) * (light * 1.8f + 0.28f), 0.75f * body * life * saturate(1.0f - length(d - float2(-0.3f, 0.4f)) / 0.42f));
            }
        }

        // water running down the glass's sides: a wavy thread behind a heavy drop
        const float sides = saturate((abs(g.x) / max(K.glass.x, 0.1f) - 0.27f) / 0.08f);
        if (sides > 0.0f && t < 7.0f) {
            const float cell = 0.055f;
            const int column = (int)floor(g.x / cell);
            [loop] for (uint n = 0u; n < 2u; ++n) {
                const int2 c = int2(column, (int)n);
                if (DirtHash(c, 131u) > 0.30f) continue;
                const float start = washAt + 0.3f + 3.0f * DirtHash(c, 133u);
                const float fall = 0.10f + 0.22f * DirtHash(c, 137u);
                const float from = K.glass.y * (0.35f + 0.60f * DirtHash(c, 139u));
                const float age = now - start;
                if (age <= 0.0f || age > 2.6f) continue;
                const float head = from - fall * age;
                if (g.y < head - 0.02f || g.y > min(from, head + 0.20f)) continue;
                const float x = ((float)column + 0.3f + 0.4f * DirtHash(c, 141u)) * cell + 0.006f * sin(g.y * 55.0f + 6.0f * DirtHash(c, 143u)) +
                                0.003f * sin(g.y * 160.0f);
                const float passed = start + (from - g.y) / fall; // when the drop went by here
                if (wiped > passed) continue;
                const float fade = saturate((2.6f - age) / 0.6f) * sides;
                const float width = max(0.0009f + 0.0007f * DirtNoise(float2(g.y * 70.0f, (float)column)), 1.2f * px);
                const float off = (g.x - x) / width;
                const float trail = saturate(1.0f - abs(off)) * saturate(1.0f - (g.y - head) / 0.20f) * step(head, g.y);
                const float2 drop = float2(g.x - x, (g.y - head) * 0.8f) / max(0.0034f, 1.6f * px);
                const float body = saturate(1.6f * (1.0f - length(drop)));
                const float water = max(trail, body) * fade;
                if (water <= 0.0f) continue;
                const float2 lensUv = i.uv + float2(-off, 0.6f * body) * (width / px) * 5.0f * K.screen.zw;
                const float3 lens = g_scene.SampleLevel(g_linear, lensUv, 0.0f).rgb;
                DirtOver(colour, alpha, lens * 1.04f + light * 0.12f, saturate(water * 0.60f));
                DirtOver(colour, alpha, float3(1.0f, 1.0f, 1.0f) * (light * 2.2f + 0.35f), water * saturate(-off * 1.4f - 0.35f) * 0.3f);
                DirtOver(colour, alpha, float3(0.0f, 0.0f, 0.0f), 0.25f * water * saturate(off * 1.6f - 0.6f));
            }
        }

        // the spray in flight from the foot
        float jet = 0.0f;
        if (!fromBlades && t < 2.2f) {
            const float front = min(speed * t, top);
            const float tail = speed * max(t - 1.25f, 0.0f);
            [loop] for (uint n = 0u; n < 2u; ++n) {
                const float nx = (n == 0u ? -0.22f : 0.22f) * K.glass.x;
                const float y = max(g.y, 0.0f);
                const float u = (g.x - nx) / (0.006f + spread * y); // -1..1 across the fan
                const float edge = saturate(1.0f - u * u);
                if (edge <= 0.0f || y > top + 0.06f) continue;
                const float inAir = saturate((front - y) / 0.12f) * saturate((y - tail) / 0.18f);
                const float tipFade = saturate((top + 0.06f - y) / 0.16f);
                const float2 flow = float2(u * 7.0f + 3.0f * (float)n, (y - speed * t) * 16.0f);
                jet = max(jet, edge * inAir * tipFade / (1.0f + 1.3f * y) * (0.75f + 1.1f * DirtNoise(flow) * DirtNoise(flow * 3.0f)));
                const float2 q = float2(u * 40.0f, (y - 0.8f * speed * t) * 70.0f);
                const int2 c = int2(floor(q));
                if (DirtHash(c, 53u + n) < 0.34f) grain = max(grain, edge * inAir * tipFade * saturate(1.0f - 2.2f * length(frac(q) - 0.5f)));
            }
        }
        jet = max(jet * 0.85f, spray * 0.75f);
        if (jet > 0.0f) {
            const float3 through = g_scene.SampleLevel(g_linear, i.uv, 3.0f).rgb;
            DirtOver(colour, alpha, through * 0.90f + light * 0.55f + 0.10f, saturate(0.45f * K.washBugs.w * jet)); // (a mist, seen through; washBugs.w: the jets' strength setting)
        }
        // (the mist that settles: a soft fan over the lower half, no grains)
        if (!fromBlades && t < 3.2f) {
            float fan = 0.0f;
            [unroll] for (uint n = 0u; n < 2u; ++n) {
                const float nx = (n == 0u ? -0.22f : 0.22f) * K.glass.x;
                const float u = (g.x - nx) / (0.10f + 0.85f * max(g.y, 0.0f));
                fan = max(fan, saturate(1.0f - u * u));
            }
            fan *= saturate((top + 0.10f - g.y) / 0.20f) * saturate(g.y / 0.08f) * saturate((t - 0.15f) / 0.35f) * saturate((3.2f - t) / 1.6f);
            fan *= saturate(1.0f - saturate(1.0f - since / 1.2f) * step(washAt, wiped)); // (a blade has just taken it off)
            const float mist = fan * (0.45f + 1.1f * DirtNoise(g * 34.0f) * DirtNoise(g * 11.0f + 5.0f));
            const float3 blurred = g_scene.SampleLevel(g_linear, i.uv, 2.5f).rgb;
            DirtOver(colour, alpha, blurred + light * 0.45f + 0.07f, saturate(0.55f * K.washBugs.w * mist));
        }
    }

    // The crack: over everything, and no blade takes it off.
    if (K.dirt2.y > 0.5f) {
        const uint seed = (uint)(K.dirt2.y + 0.5f);
        const float2 knock = float2((DirtHash(int2((int)seed, 3), 121u) - 0.5f) * 0.82f * K.glass.x, (0.22f + 0.52f * DirtHash(int2((int)seed, 4), 123u)) * K.glass.y);
        const float big = 0.85f + 1.15f * DirtHash(int2((int)seed, 6), 127u); // small chips to large ones
        const float2 d = (g - knock) / big;
        if (abs(d.x) < 0.66f && abs(d.y) < 0.40f) {
            const float shade = CrackCover(d - float2(px, -px) / big, px / big, seed);
            const float line_ = CrackCover(d, px / big, seed);
            DirtOver(colour, alpha, float3(0.0f, 0.0f, 0.0f), 0.55f * shade);
            DirtOver(colour, alpha, float3(0.90f, 0.93f, 0.95f) * saturate(light * 2.5f + 0.30f), saturate(line_));
        }
    }

    alpha *= saturate(K.glass.z);
    if (alpha <= 0.002f) discard;
    colour /= max(alpha / max(saturate(K.glass.z), 1e-3f), 1e-4f);
    if (K.optics2.z > 0.5f) colour = LinearToSrgb(saturate(colour));
    return float4(colour, alpha);
}
