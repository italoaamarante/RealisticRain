#pragma once
// Follows the structure of each frame on the game's immediate context: render-target/depth bindings, draws,
// clears, copies and the pixel-shader resources read by draws. Two uses:
//  1. Diagnostics: a detailed per-pass dump of a few frames (Debug -> "Capture frame structure"), used to understand
//     the game's compositor and to validate the heuristics below on the user's exact setup (snowymoon, DLSS...).
//  2. Runtime: identify the scene depth buffer.
//
// Lifetime rule: the game creates and destroys views and textures at any time (loading, resolution changes, exit), and
// a freed object's address is soon reused by a new one. The tracker never dereferences a pointer it did not obtain in
// the current call: resources are inspected through GetResource (a counted reference) at bind time and described
// right away; across calls only identities and descriptions are kept. The only references it holds are those of the
// render target and depth buffer of the pass in progress (bound by the game anyway), released at the next binding, at
// Present and before the swap chain resizes - holding game objects longer delays the game's own teardown (measured:
// exit 9 s -> 88 s), and a back buffer still held when the game unbinds it with ClearState (not hooked) makes its
// ResizeBuffers fail with DXGI_ERROR_INVALID_CALL.

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "config/config.h"
#include "graphics/scene_depth_choice.h"
#include "graphics/view_numbering.h"
#include "hooks/d3d11_hooks.h"

namespace rr::gfx {

struct TexInfo {
    UINT width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT samples = 1;
    UINT bindFlags = 0;
    UINT id = 0;
};

// The pass in progress, as seen by a draw.
struct PassState {
    UINT index = 0;      // pass number within the frame
    UINT rtCount = 0;    // bound render targets
    TexInfo rt0;
    bool sceneDepth = false; // the scene depth buffer is bound
    bool mainView = false;   // ... and holds this frame's main view: its G-buffer ran (see SceneDepthFilled)
    UINT drawIndex = 0;  // draw number within the pass
    int view = -1;       // the deferred view the pass belongs to (FrameTracker::ViewLayout), -1 none
    bool sideView = false; // ... another view than the main one of a picture of several, with the scene depth bound
};

// Summary of one render-target binding ("pass") in the current frame. Pointers are identities only.
struct PassSummary {
    const void* rt0 = nullptr;
    const void* depth = nullptr;
    UINT draws = 0;
    UINT fullscreenDraws = 0; // Draw(3) / Draw(4) style
};

class FrameTracker {
public:
    void Attach(ID3D11Device* device, ID3D11DeviceContext* context);
    void Detach();
    void SetBackBuffer(ID3D11Resource* backBuffer);

    hooks::ContextCallbacks Callbacks();

    // Called at Present: closes the frame (writes a capture if one is running) and starts the next.
    void EndFrame();
    // Called before the swap chain resizes: drops the pass references. Returns whether one of them was the back buffer.
    bool ReleasePassReferences();
    void RequestCapture(int frames, const std::filesystem::path& file);
    bool Capturing() const { return captureFramesLeft_ > 0; }

    // Diagnostics for the log (every minute; RenderReport clears the counts, SessionRenderReport keeps the session's): what the
    // frames since showed - where the water went in (the separate final pass, before the HUD's first draw, or at Present), when
    // the scene depth was ready and whether something else copied or cleared it afterwards (a layer such as ReShade's depth
    // add-on), the scene depth's switches, the game's raindrops hidden or why not, the user interface drawn over the picture, and
    // the full-screen draws into the back buffer (the game's own final copy, and any layer's effects drawn over the picture).
    std::string RenderReport();
    std::string SessionRenderReport() const;
    // The last completed frame in a few bytes (the flight recorder's record, src/core/flight_recorder.h), filled at EndFrame.
    struct FrameSummary {
        std::uint8_t waterPoint = 0; // 0 none (the water at Present), 1 the separate final pass, 2 before the HUD's first draw
        std::uint8_t readyBy = 0;    // the scene depth ready: 0 not, 1 at a pass end, 2 at the game's copy, 3 before its discard
        std::uint8_t drops = 4;      // the game's raindrops: 0 hidden, 1 kept by the setting, 2 kept in another view, 3 their shader on
                                     // another depth than the scene's, 4 not seen
        std::uint8_t uiDraws = 0, bbFullscreen = 0; // draws into the back buffer once the depth was ready (clamped to 255)
        bool depthSwitched = false, depthLost = false, depthStable = false, copiedAfterReady = false, clearedAfterReady = false;
        std::uint16_t depthW = 0, depthH = 0; // the scene depth's size (0: none)
    };
    const FrameSummary& LastFrameSummary() const { return lastSummary_; }

    // Results from the last completed frame.
    bool HasSceneDepth() const { return sceneDepthId_ && stableFrames_ >= kStableFrames; }
    // The scene depth's convention, from the value the game clears it to: 1 reversed (cleared to 0), 0 standard (cleared to
    // 1), -1 not seen yet.
    int SceneDepthReversed() const { return sceneDepthClear_ < 0.0f ? -1 : (sceneDepthClear_ < 0.5f ? 1 : 0); }
    UINT LastFrameDraws() const { return lastDraws_; }
    UINT LastFramePassCount() const { return lastPassCount_; }

    // The game's picture as several views side by side - its multi-monitor modes (r_multimon_mode 1 to 4): each view is a
    // deferred view of its own (G-buffer, lighting, transparent pass and the glass layer, on a depth cleared for it; in mode 4 at
    // 1920x1080 with three views, 640x1080 targets shared by the views, session 167a), then tonemapped and copied into its own
    // part of the back buffer. Learnt each frame and published at EndFrame: a view starts at a G-buffer pass (three targets or
    // more) on a view-sized depth cleared since the last one - on a depth of the picture's views, once those are known: the
    // mirrors the game draws as deferred views at a high mirror quality take no number (view_numbering.h; a Scania Touring's
    // six left the middle view of three without one, session s206); its picture is followed through the full-screen passes after it
    // (a pass's target takes the view of the picture its first shader resource holds) to the back buffer, where the viewport
    // says where the view lies. The main view is the one in the middle of the picture: the water is drawn there, its depth is
    // the scene depth, its glass and its raindrops are the ones read. The other views (side views) give their depth, their glass
    // and their raindrops' constants through their own events (onViewDepthReady, onDraw's PassState::sideView, onViewGlassDrops).
    static constexpr UINT kMaxViews = 8;
    struct ViewPlace {
        D3D11_RECT rect{};          // its rectangle in the back buffer
        UINT width = 0, height = 0; // the size it is rendered at (its depth)
        bool placed = false;        // it reached the back buffer last frame
    };
    struct ViewLayout {
        UINT screenViews = 0;                   // views that reached the back buffer last frame
        int main = -1;                          // the main view's number in the frame, -1: none
        D3D11_RECT rect{};                      // its rectangle in the back buffer
        UINT renderWidth = 0, renderHeight = 0; // the size it is rendered at (its depth)
        UINT count = 0;                         // views rendered last frame, in their order (the numbers the events carry)
        std::array<ViewPlace, kMaxViews> views{};
        bool Multi() const { return screenViews >= 2 && main >= 0; }
    };
    const ViewLayout& Layout() const { return layout_; }
    // The layout with this frame's views so far (their rectangles as copied to the back buffer this frame): the water drawn before
    // the HUD takes each view's place from its own frame - ETS2 1.62 renders the two side views of mode 4 in either order, swapping
    // them while the head turns (session s168b), and a view's number is its place in the frame's order.
    ViewLayout CurrentViews() const;

    // Mid-frame events, raised from inside the game's D3D11 calls on the render thread (at most once per frame each).
    // Scene depth complete: the game copies its depth after the G-buffer pass, or stops using it. Depth buffers are
    // often discarded at the end of the frame, so Present is too late to read them. When the game fills the scene depth
    // through a G-buffer (several render targets), only after that pass: in its rain the game first renders the view
    // its windshield drops refract into the same depth buffer (a single-target pass, then a clear) - that depth holds
    // the sky and little else. A clear of the scene depth after the event re-arms it, should another such pass come first.
    std::function<void(ID3D11Resource* depth)> onSceneDepthReady;
    // The tonemapped scene is complete and the final pass (upscale + HUD) is about to bind the back buffer: drawing
    // into `scene` now puts the water under the HUD. Detected as a pass of fullscreen draws only into a color target
    // of at least half the output size, immediately followed by the back-buffer binding.
    std::function<void(ID3D11Resource* scene)> onBeforeFinalPass;
    void ForceHudFirstDraw(bool on) { forceHudFirstDraw_ = on; }
    // Robustness item 3: the scene depth told by the game's own raindrop draw (ResolveDropAnchor). Off: only counted (the frame
    // structure's "the raindrop draw's depth" part). Tests: the structural rule denied the raindrop draw's depth, as on a PC where
    // it takes another depth.
    void SetDropAnchor(bool on);
    bool DropAnchor() const { return dropAnchor_; }
    void ForceDepthWrong(bool on) { forceDepthWrong_ = on; }
    struct DropAnchorTotals {
        std::uint64_t frames = 0, differs = 0, taken = 0, held = 0; // since the start (RenderCounts' anchor parts, not reset by a report)
        bool on = false, owns = false;                              // the switch; the depth in use set or confirmed by the anchor
    };
    DropAnchorTotals DropAnchorStatus() const {
        DropAnchorTotals t = anchorTotals_;
        t.on = dropAnchor_;
        t.owns = anchorOwnsDepth_;
        return t;
    }
    // Every draw with its complete arguments and pass (the game's pipeline state is still bound).
    std::function<void(const hooks::DrawArgs& args, const PassState& pass)> onDraw;
    // The game's raindrop draws in the cabin's depth range (draw 0: the windshield, 1: the side windows, as measured on
    // the DAF XF), right before each runs - also when they are left out (Hide): the vertex shader's constant buffer bound
    // to slot 0 with its range (first register, count), holding the window's frame and, for the windshield, the blades.
    std::function<void(UINT draw, ID3D11Buffer* constants, UINT first, UINT num)> onGameGlassDrops;
    // A raindrop draw about to be left out (Hide), its state still bound: true keeps it - glass whose water the plugin does not
    // simulate, a bus's passenger windows with [Visual] BusPassengerWindows off (RainSystem::KeepGameDropDraw).
    std::function<bool()> keepGameDrop;
    // A picture of several views (ViewLayout): a side view's depth complete (as onSceneDepthReady), and its raindrop draws (as
    // onGameGlassDrops, the first four), with the view's number.
    std::function<void(int view, ID3D11Resource* depth)> onViewDepthReady;
    std::function<void(int view, UINT draw, ID3D11Buffer* constants, UINT first, UINT num)> onViewGlassDrops;
    // The side views' raindrops left out too (Hide): their water is drawn (RainSystem::SideViewsDrawn).
    void HideSideViewDrops(bool on) { hideSideDrops_ = on; }
    // VR (the game started with -experimental_vr and a headset runtime): each view is an eye, rendered in the views' targets and
    // then copied into an eye texture the game hands the headset; the eye's user interface is drawn over that texture in a later
    // pass (ETS2 1.62.3, -openvr on SteamVR's null headset, session s177f: eyes of 1392x1544 into eye textures of 1856x2056 that go
    // round a ring, the first eye's to the right half of the window's mirror). onBeforeEyeUi: a view's eye texture, right before the
    // first draw of that later pass that is not a full-screen copy - drawing into it now puts the water under the interface, in the
    // headset.
    void SetVr(bool on) { vr_ = on; }
    std::function<void(int view, ID3D11Resource* eyeTexture)> onBeforeEyeUi;

    // The game's own raindrops on its glass (only in its rain): after the transparent pass it draws them as particles in
    // the cabin's depth range into a full-size signed-normalized target bound with the scene depth - the offsets its
    // tonemap pass refracts the picture by (measured: one draw per window group, windshield and side windows). With Hide
    // those draws are left out (the plugin's water replaces them); nothing else in that pass is touched.
    void SetGameGlassDrops(GameDrops mode) { gameDrops_ = mode; }
    // How many of the game's raindrop draws were left out in the frame that ended last (0: none, the game's drops showed).
    UINT HiddenDropDraws() const { return lastHidden_; }
    // Debug (harness "skip"): leaves out the game's draws [first, first + count) of pass `pass` (as numbered in the frame
    // captures; they keep their numbers), to find which draw paints something. A negative pass turns it off.
    void SetDrawSkip(int pass, int first, int count);
    // Probe of the game's own rain (harness "probe_rain <frames>"): every 30th frame for that many frames, the constants
    // of its drop draws (the window frame: draw 0 windshield, draw 1 side windows) and of its windshield simulation pass
    // (three targets, the first RGBA32F of at most 512 texels: the wiper blades) are copied as they are drawn and logged
    // a few frames later. Logging only: nothing the game draws changes.
    void SetRainProbe(int frames);

    // Hook entry points (render thread).
    void OnSetRenderTargets(UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv);
    bool OnBeforeDraw(hooks::DrawKind kind, UINT count, UINT instances); // true: the game's draw is left out
    void OnAfterDraw(hooks::DrawKind kind, UINT count, UINT instances);
    void OnDrawArgs(const hooks::DrawArgs& args);
    void OnClearDepth(ID3D11DepthStencilView* dsv, UINT flags, float depth, UINT8 stencil);
    void OnClearRenderTarget(ID3D11RenderTargetView* rtv, const FLOAT color[4]);
    void OnAfterCopy(ID3D11Resource* dst, ID3D11Resource* src);
    void OnBeforeDiscard(ID3D11Resource* resource);
    void OnSetShaderResources(UINT start, UINT count, ID3D11ShaderResourceView* const* srvs);

private:
    static constexpr int kStableFrames = 30;

    struct DepthUse {
        TexInfo info;
        UINT draws = 0;
        bool withColor = false; // bound together with a color target of the same size (not a shadow/depth-only pass)
        UINT rtWidth = 0, rtHeight = 0; // the last color target bound with it while none of its size was (diagnostics)
    };

    // The scene depth holds the main view: its G-buffer pass ran this frame, or the game draws none (see onSceneDepthReady).
    bool SceneDepthFilled() const { return gbufferSeen_ || !lastFrameGbuffer_; }
    // The pass in progress belongs to the main view, or the picture is a single view (ViewLayout).
    bool InMainView() const { return !layout_.Multi() || EventView() == layout_.main; }
    // The view the game is drawing (a picture of several views): none between a clear of the views' depth and the next view's
    // G-buffer - the game's rain draws the picture its drops refract into there, on the same depth.
    int EventView() const { return layout_.Multi() && !viewDepthCleared_ ? currentView_ : -1; }
    void DepthReady(ID3D11Resource* depth); // the main view's depth to onSceneDepthReady, a side view's to onViewDepthReady
    void LogPlacement(int view, const D3D11_VIEWPORT& vp); // frame capture: how a view's picture is placed (FollowViewPicture)
    void FollowViewPicture(); // a full-screen draw: its target takes the view its first shader resource holds (OnBeforeDraw)
    void PublishViews();      // EndFrame: the views that reached the back buffer, the main one
    TexInfo Describe(ID3D11Resource* liveResource);
    std::string Name(ID3D11Resource* liveResource);
    std::string ObjectId(const void* object, char prefix);
    std::string DrawStateLine();
    void Log(std::string line);

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    const void* backBuffer_ = nullptr; // identity only
    UINT bbWidth_ = 0, bbHeight_ = 0;

    // Rain probe (SetRainProbe): the main view's first kProbeDrops raindrop draws (vertex shader; one kind each) and the game's
    // windshield simulation pass (pixel shader), each with a ring of staging copies. (2026-11-16: the drop draws were probed with
    // their draw index as the kind while only 3 kinds existed - the third wrote into the simulation's slots, a fourth past the
    // arrays. Each drop draw has its own kind now, and the index is checked.)
    struct ProbeSlot {
        Microsoft::WRL::ComPtr<ID3D11Buffer> staging;
        UINT first = 0, constants = 0, frame = 0;
        bool pending = false;
        std::string where; // (a drop draw: the depth bound and the viewport when it was taken)
    };
    static constexpr int kProbeDrops = 6, kProbeSimulation = kProbeDrops, kProbeKinds = kProbeDrops + 1, kProbeRing = 3, kProbeConstants = 64;
    ProbeSlot probe_[kProbeKinds][kProbeRing];
    int probeFramesLeft_ = 0, probeRing_ = 0;
    UINT probeFrame_ = 0;
    bool probeTaken_[kProbeKinds] = {};
    void ProbeConstants(int kind, bool pixelShader, std::string where = {});
    void ReadProbes();

    std::unordered_map<std::uint64_t, UINT> ids_; // (address, size, format) -> stable id for the capture log
    UINT nextId_ = 1;

    std::unordered_map<const void*, DepthUse> depthUses_; // this frame
    const void* currentDepth_ = nullptr;
    DepthUse* currentUse_ = nullptr; // the bound depth's entry of depthUses_ (null: none bound, or the map was cleared since)
    const void* lastGbufferDepth_ = nullptr; // this frame: the depth of the last pass with several render targets (identity only)
    std::vector<DepthCandidate> depthCandidates_; // EndFrame's choice (kept to reuse the allocation)
    std::vector<const void*> depthCandidateIds_;

    // Current pass (for the final-pass detection).
    Microsoft::WRL::ComPtr<ID3D11Resource> passRt0_, passDepth_;
    TexInfo passRt0Info_;
    bool passHasDepth_ = false;
    UINT passRtCount_ = 0;
    PassState passState_;
    UINT passDraws_ = 0, passFullscreen_ = 0;
    bool depthReadyFired_ = false, finalPassFired_ = false;
    bool hudDrawLogged_ = false; // the water went in before the HUD's first draw into the back buffer (OnBeforeDraw)
    bool discardLogged_ = false; // the game was seen discarding its scene depth (OnBeforeDiscard)
    bool finalPassSeen_ = false;  // this frame had the separate final pass (OnSetRenderTargets)
    int framesWithoutFinalPass_ = 0;
    static constexpr int kNoFinalPassFrames = 60;
    // The test harness's `hud_path first_draw`: the separate final pass is not used and the water goes in before the HUD's
    // first draw into the back buffer, as in a game without such a pass - so that way can be tested on a setup that has one.
    bool forceHudFirstDraw_ = false;
    // The raindrop draw's depth (robustness item 3): this frame's drop passes told by the raindrop shader, each depth once (a raw
    // identity and its description - never a reference: the game's depth must stay free to go at a resize), the anchor of the last
    // frames, and whether the depth in use was set or confirmed by it.
    struct DropAnchorSeen {
        const void* id = nullptr;
        TexInfo info;
        UINT area = 0, draws = 0;
    };
    std::array<DropAnchorSeen, 4> anchorSeen_{};
    UINT anchorSeenCount_ = 0;
    const void* anchorLastId_ = nullptr;
    TexInfo anchorLastInfo_;
    int anchorStreak_ = 0, anchorHeldFrames_ = 0;
    bool anchorOwnsDepth_ = false, anchorConfirmLogged_ = false;
    // On by default since 2026-11-16 (the user's drive: the structural choice took a 1024x1024 depth for ~170 ms some 7 times a
    // minute; the raindrop draw's depth agreed with the right one in every frame of every run - er03, ar02, er09)
    bool dropAnchor_ = true, forceDepthWrong_ = false;
    UINT multiViewQuiet_ = 60; // frames since the picture last reached the back buffer as two views or more (a single view assumed at start)
    UINT viewsOnScreen_ = 0;   // the views that reached the back buffer in the last frame (PublishViews), voted for or not
    DropAnchorTotals anchorTotals_;
    static constexpr int kAnchorStreak = 5, kAnchorHold = 30;
    void NoteDropAnchorDraw();
    void ForgetDropAnchor();
    // The game renders its 3D view at 25 % (r_scale; DLSS and FSR ultra performance: 33 %) to 400 % of the output: its scene depth
    // and its raindrop pass count from a quarter of the back buffer's width and height on.
    static constexpr UINT kMinScale = 4;
    bool gbufferSeen_ = false;      // this frame: a pass with several render targets on the scene depth
    bool lastFrameGbuffer_ = false; // the previous frame had one (the depth-ready event waits for it)
    GameDrops gameDrops_ = GameDrops::Keep;
    bool passGlassDrops_ = false; // the pass in progress is the game's raindrop pass (see SetGameGlassDrops)
    DXGI_FORMAT passRt0ViewFormat_ = DXGI_FORMAT_UNKNOWN; // RT0's view format: a typeless texture's SNORM view counts too
    UINT passDropIndex_ = 0;                              // the game's raindrop draws so far in the pass in progress
    // Pixel shaders of the game's raindrop draws, learnt in its raindrop pass: once known, their draws in the cabin's depth
    // range are the game's raindrops in any pass (OnBeforeDraw). Identity only, never dereferenced.
    std::array<const void*, 8> dropShaders_{};
    UINT dropShaderCount_ = 0;
    std::vector<std::string> dropPassesLogged_; // passes the shaders alone recognised, logged once each
    int skipPass_ = -1, skipFirst_ = 0, skipCount_ = 0;
    UINT hidden_ = 0, lastHidden_ = 0; // raindrop draws left out this frame / the last one (logged when it starts or stops)
    UINT passCount_ = 0, lastPassCount_ = 0;
    UINT frameDraws_ = 0, lastDraws_ = 0;
    std::vector<PassSummary> passes_;

    const void* sceneDepthId_ = nullptr; // identity only
    float sceneDepthClear_ = -1.0f;      // the depth value the scene depth was last cleared to (-1: not seen)
    TexInfo sceneDepthInfo_;
    int stableFrames_ = 0;
    // No scene depth: its candidates are logged after kNoDepthReport frames, again when they change (at most every
    // kNoDepthReport frames) and every kNoDepthRepeat frames.
    static constexpr int kNoDepthReport = 600, kNoDepthRepeat = 36000;
    int framesWithoutDepth_ = 0;
    std::string noDepthReported_;          // the candidates of the last report (sizes, formats, samples), empty: none since a depth
    std::uint64_t noDepthReportFrame_ = 0; // frameIndex_ of the last report

    int captureFramesLeft_ = 0;
    std::filesystem::path captureFile_;
    std::vector<std::string> captureLines_;
    std::array<std::string, 4> psSrvNames_; // capture only
    std::uint64_t frameIndex_ = 0;

    // Views (ViewLayout), this frame.
    bool hideSideDrops_ = false;
    bool vr_ = false;                               // SetVr
    std::array<bool, kMaxViews> eyeUiFired_{};      // this frame: onBeforeEyeUi raised for that view's eye texture
    struct ViewSeen {
        const void* depth = nullptr; // identity only
        UINT width = 0, height = 0;
        D3D11_RECT rect{};
        bool rectKnown = false;
    };
    std::array<ViewSeen, kMaxViews> views_{};
    UINT viewCount_ = 0;
    int currentView_ = -1;
    // Which views take a number: the picture's own, not the mirrors the game draws as deferred views too (view_numbering.h).
    ViewNumbering numbering_;
    static_assert(ViewNumbering::kMaxViews == static_cast<int>(kMaxViews));
    int currentOther_ = -1;                 // the view being drawn has no number: its tag (ViewNumbering::Start), -1: none
    const void* currentOtherDepth_ = nullptr;
    int othersLogged_ = 0;                  // the most views without a number in a frame the log has told of
    bool viewDepthCleared_ = true;                    // a view-sized depth was cleared since the last G-buffer pass
    std::unordered_map<const void*, int> viewTags_;   // textures holding a view's picture (identity only) -> the view
    ViewLayout layout_;
    int mainCandidate_ = -1, mainVotes_ = 0;
    const void* mainDepth_ = nullptr; // the main view's depth last frame (identity only): the scene depth (ChooseSceneDepth)
    std::string layoutLogged_;

    // Diagnostics (RenderReport): counts since the last report and for the session, and this frame's flags.
    struct RenderCounts {
        std::uint64_t frames = 0;
        std::uint64_t waterFinalPass = 0, waterHudDraw = 0, waterNeither = 0;
        std::uint64_t readyPassEnd = 0, readyCopy = 0, readyDiscard = 0, readyNone = 0;
        std::uint64_t copiesAfterReady = 0, clearsAfterReady = 0;
        std::uint64_t noDepth = 0, depthSwitches = 0, depthLost = 0;
        // (robustness item 3: frames with a raindrop pass's depth; of them, another depth than the structural rule's; the anchor
        // taken over the structural rule; the anchor's depth kept through frames without that pass)
        std::uint64_t anchorFrames = 0, anchorDiffers = 0, anchorTaken = 0, anchorHeld = 0;
        std::uint64_t dropsHidden = 0, dropsKept = 0, dropsOtherView = 0, dropsOffDepth = 0, dropsNone = 0, dropSwitches = 0;
        std::uint64_t uiFrames = 0, noUiFrames = 0;
        std::uint64_t bbFullscreen = 0, bbFullscreenAfterUi = 0;
        void Add(const RenderCounts& o);
    };
    static std::string FormatCounts(const RenderCounts& c);
    RenderCounts counts_, totals_;
    int frameReadyBy_ = 0;     // 0 not ready, 1 a pass end, 2 the game's copy, 3 before its discard
    // The depth taken again at the game's own copy when a pass end came first this frame (TM True Realism, 2026-12-16): a layer's
    // pass that binds the scene depth and leaves it before the cabin is drawn ended "the pass" early in one frame of two - the
    // cabin's interior missing from the depth in every other picture (the GameGlass view's instrument covers changing colour frame
    // by frame), the side window's water by the A-pillar shown and hidden with it. The game's copy is the moment it is whole.
    bool retakenAtCopy_ = false;
    bool retakeLogged_ = false;
    bool frameHudDraw_ = false; // the water's point was the HUD's first draw
    bool frameDropSeen_ = false, frameDropKept_ = false, frameDropOtherView_ = false, frameDropOffDepth_ = false;
    UINT frameUiDraws_ = 0, frameBbFullscreen_ = 0;
    bool frameDepthSwitched_ = false, frameDepthLost_ = false, frameCopied_ = false, frameCleared_ = false;
    FrameSummary lastSummary_;
    // Lines that could come every frame: at most one per interval, with the number left out since.
    double dropLineAt_ = -1e9, depthLineAt_ = -1e9;
    UINT dropLinesSkipped_ = 0, depthLinesSkipped_ = 0;
};

const char* FormatName(DXGI_FORMAT f);

} // namespace rr::gfx
