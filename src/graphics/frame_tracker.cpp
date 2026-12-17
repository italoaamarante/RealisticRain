#include "graphics/frame_tracker.h"

#include <d3d11_1.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>

#include "hooks/shader_hooks.h"
#include "simulation/projection_finder.h"
#include "utils/log.h"
#include "utils/seh.h"

namespace rr::gfx {

using Microsoft::WRL::ComPtr;

namespace {
FrameTracker* g_tracker = nullptr;

double NowSeconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// Every callback runs inside one of the game's own D3D11 calls: an access violation or exception in the tracker switches the
// tracker off (and with it the water's injection points), never the game.
template <class F>
void Guarded(F&& f) {
    if (!g_tracker) return;
    unsigned long code = 0;
    if (!GuardedInvoke(f, &code)) {
        g_tracker = nullptr;
        LogError("Exception {:#010x} in the frame tracker; it is off for this session (the water falls back to Present)", code);
    }
}

void CbSetRT(UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) { Guarded([&] { g_tracker->OnSetRenderTargets(n, rtvs, dsv); }); }
void CbSetSRV(UINT s, UINT n, ID3D11ShaderResourceView* const* srvs) { Guarded([&] { g_tracker->OnSetShaderResources(s, n, srvs); }); }
bool CbBeforeDraw(hooks::DrawKind k, UINT c, UINT i) {
    bool skip = false;
    Guarded([&] { skip = g_tracker->OnBeforeDraw(k, c, i); });
    return skip;
}
void CbAfterDraw(hooks::DrawKind k, UINT c, UINT i) { Guarded([&] { g_tracker->OnAfterDraw(k, c, i); }); }
// A direct draw: counted, then given on with its arguments - one guarded call for both (the hook calls this one alone).
void CbDrawArgs(const hooks::DrawArgs& a) {
    Guarded([&] {
        g_tracker->OnAfterDraw(a.kind, a.count, a.instances);
        g_tracker->OnDrawArgs(a);
    });
}
void CbClearDepth(ID3D11DepthStencilView* d, UINT f, float z, UINT8 s) { Guarded([&] { g_tracker->OnClearDepth(d, f, z, s); }); }
void CbClearRT(ID3D11RenderTargetView* r, const FLOAT c[4]) { Guarded([&] { g_tracker->OnClearRenderTarget(r, c); }); }
void CbCopy(ID3D11Resource* d, ID3D11Resource* s) { Guarded([&] { g_tracker->OnAfterCopy(d, s); }); }
void CbDiscard(ID3D11Resource* r) { Guarded([&] { g_tracker->OnBeforeDiscard(r); }); }

// Counted reference to the resource behind a view. The view is alive (the game is binding or using it right now).
ComPtr<ID3D11Resource> ResourceOf(ID3D11View* view) {
    ComPtr<ID3D11Resource> r;
    if (view) view->GetResource(&r);
    return r;
}

bool SameTexture(const TexInfo& a, const TexInfo& b) { return a.width == b.width && a.height == b.height && a.format == b.format; }

bool IsSignedNormalized(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_SNORM || f == DXGI_FORMAT_R8G8_SNORM || f == DXGI_FORMAT_R16G16_SNORM || f == DXGI_FORMAT_R16G16B16A16_SNORM;
}
} // namespace

const char* FormatName(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "RGBA8";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "RGBA8_SRGB";
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return "RGBA8_TYPELESS";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "BGRA8";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "BGRA8_SRGB";
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return "BGRA8_TYPELESS";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "RGB10A2";
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return "RGB10A2_TYPELESS";
    case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10F";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "RGBA16F";
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return "RGBA16_TYPELESS";
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return "RGBA32F";
    case DXGI_FORMAT_R16G16_FLOAT: return "RG16F";
    case DXGI_FORMAT_R16_FLOAT: return "R16F";
    case DXGI_FORMAT_R32_FLOAT: return "R32F";
    case DXGI_FORMAT_R32_TYPELESS: return "R32_TYPELESS";
    case DXGI_FORMAT_D32_FLOAT: return "D32F";
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return "D24S8";
    case DXGI_FORMAT_R24G8_TYPELESS: return "R24G8_TYPELESS";
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return "D32FS8";
    case DXGI_FORMAT_R32G8X24_TYPELESS: return "R32G8X24_TYPELESS";
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return "R32F_X8X24";
    case DXGI_FORMAT_D16_UNORM: return "D16";
    case DXGI_FORMAT_R16_TYPELESS: return "R16_TYPELESS";
    case DXGI_FORMAT_R8_UNORM: return "R8";
    case DXGI_FORMAT_R8G8_UNORM: return "RG8";
    case DXGI_FORMAT_R16G16_UNORM: return "RG16";
    case DXGI_FORMAT_R32_UINT: return "R32U";
    case DXGI_FORMAT_R32G32_FLOAT: return "RG32F";
    case DXGI_FORMAT_BC1_UNORM: return "BC1";
    case DXGI_FORMAT_BC3_UNORM: return "BC3";
    default: break;
    }
    static thread_local char buf[16];
    std::snprintf(buf, sizeof(buf), "fmt%u", static_cast<unsigned>(f));
    return buf;
}

void FrameTracker::Attach(ID3D11Device* device, ID3D11DeviceContext* context) {
    device_ = device;
    context_ = context;
    g_tracker = this;
}

void FrameTracker::Detach() {
    g_tracker = nullptr;
    depthUses_.clear();
    currentUse_ = nullptr;
    lastGbufferDepth_ = nullptr;
    sceneDepthId_ = nullptr;
    passRt0_.Reset();
    passDepth_.Reset();
    stableFrames_ = 0;
    ids_.clear();
    ForgetDropAnchor();
    dropShaderCount_ = 0; // the next device's shaders may reuse the addresses
    numbering_.Forget();  // and its depth buffers the addresses of the picture's views'
}

void FrameTracker::SetBackBuffer(ID3D11Resource* bb) {
    backBuffer_ = bb;
    if (bb) {
        const TexInfo t = Describe(bb);
        bbWidth_ = t.width;
        bbHeight_ = t.height;
    } else {
        // Swap chain resize: the game recreates its render targets, start over.
        bbWidth_ = bbHeight_ = 0;
        sceneDepthId_ = nullptr;
        stableFrames_ = 0;
        ForgetDropAnchor();
        numbering_.Forget();
    }
}

bool FrameTracker::ReleasePassReferences() {
    const bool heldBackBuffer = passRt0_ && passRt0_.Get() == backBuffer_;
    passRt0_.Reset();
    passDepth_.Reset();
    passRt0Info_ = {};
    passHasDepth_ = false;
    return heldBackBuffer;
}

hooks::ContextCallbacks FrameTracker::Callbacks() {
    hooks::ContextCallbacks cb;
    cb.onSetRenderTargets = &CbSetRT;
    cb.onSetShaderResources = &CbSetSRV;
    cb.onBeforeDraw = &CbBeforeDraw;
    cb.onAfterDraw = &CbAfterDraw;
    cb.onAfterDrawArgs = &CbDrawArgs;
    cb.onClearDepth = &CbClearDepth;
    cb.onClearRenderTarget = &CbClearRT;
    cb.onAfterCopy = &CbCopy;
    cb.onBeforeDiscard = &CbDiscard;
    return cb;
}

TexInfo FrameTracker::Describe(ID3D11Resource* r) {
    if (!r) return {};
    TexInfo info;
    D3D11_RESOURCE_DIMENSION dim;
    r->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d;
        static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
        info.width = d.Width;
        info.height = d.Height;
        info.format = d.Format;
        info.samples = d.SampleDesc.Count;
        info.bindFlags = d.BindFlags;
    }
    // Stable id for the capture log, keyed by identity + description (never dereferenced).
    const std::uint64_t key = (reinterpret_cast<std::uintptr_t>(r) * 0x9E3779B97F4A7C15ull) ^ (std::uint64_t{info.width} << 40) ^
                              (std::uint64_t{info.height} << 20) ^ static_cast<std::uint64_t>(info.format);
    auto [it, inserted] = ids_.try_emplace(key, nextId_);
    if (inserted) ++nextId_;
    if (ids_.size() > 16384) ids_.clear();
    info.id = it->second;
    return info;
}

std::string FrameTracker::Name(ID3D11Resource* r) {
    if (!r) return "-";
    if (r == backBuffer_) return "BACKBUFFER";
    const TexInfo t = Describe(r);
    if (t.width == 0) return std::format("res#{}", t.id);
    return std::format("t{} {}x{} {}{}", t.id, t.width, t.height, FormatName(t.format), t.samples > 1 ? std::format(" x{}", t.samples) : "");
}

void FrameTracker::Log(std::string line) { captureLines_.push_back(std::move(line)); }

void FrameTracker::OnSetRenderTargets(UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    ++passCount_;
    ComPtr<ID3D11Resource> depth = ResourceOf(dsv);
    ComPtr<ID3D11Resource> rt0 = (n > 0 && rtvs) ? ResourceOf(rtvs[0]) : nullptr;
    const bool depthStable = HasSceneDepth();

    // Events about the pass that is ending: they run before the game's new binding takes effect.
    if (depthStable && SceneDepthFilled() && !depthReadyFired_ && passDepth_ && passDepth_.Get() == sceneDepthId_ && depth.Get() != sceneDepthId_) {
        depthReadyFired_ = true;
        if (frameReadyBy_ == 0) frameReadyBy_ = 1;
        if (captureFramesLeft_ > 0) Log("  -- scene depth ready (pass end)");
        DepthReady(passDepth_.Get());
    }
    // At least half the output: smaller full-screen passes right before the back buffer (bloom, exposure) are not the picture. At a
    // lower render scale the water goes in before the HUD's first draw instead (OnBeforeDraw).
    // (not in a picture of several views: each view's tonemapped picture is copied into the back buffer, and two monitors' are half
    // its width - session s169e: the water went into the left view's own picture, before the views were placed. The water goes in
    // before the HUD's first draw or at Present then, once every view lies in the picture.)
    if (!finalPassFired_ && !forceHudFirstDraw_ && !layout_.Multi() && rt0 && rt0.Get() == backBuffer_ && passRt0_ && passRt0_.Get() != backBuffer_ && !passHasDepth_ && passDraws_ > 0 &&
        passFullscreen_ == passDraws_ && passRt0Info_.samples == 1 && passRt0Info_.width * 2 >= bbWidth_ && passRt0Info_.height * 2 >= bbHeight_) {
        finalPassFired_ = finalPassSeen_ = true;
        if (onBeforeFinalPass) onBeforeFinalPass(passRt0_.Get());
    }

    currentDepth_ = depth.Get();
    passDepth_ = depth;
    passRt0_ = rt0;
    passRt0Info_ = rt0 ? Describe(rt0.Get()) : TexInfo{};
    passHasDepth_ = depth != nullptr;
    passDraws_ = passFullscreen_ = 0;
    passDropIndex_ = 0;
    passRtCount_ = 0;
    for (UINT i = 0; i < n && rtvs; ++i)
        if (rtvs[i]) ++passRtCount_;
    passRt0ViewFormat_ = DXGI_FORMAT_UNKNOWN;
    if (n > 0 && rtvs && rtvs[0]) {
        D3D11_RENDER_TARGET_VIEW_DESC vd{};
        rtvs[0]->GetDesc(&vd);
        passRt0ViewFormat_ = vd.Format;
    }
    passState_ = PassState{passCount_ - 1, passRtCount_, passRt0Info_, depth && depth.Get() == sceneDepthId_, 0};
    if (depth && passRtCount_ >= 2) lastGbufferDepth_ = depth.Get();
    if (passState_.sceneDepth && passRtCount_ >= 2) gbufferSeen_ = true;
    passState_.mainView = passState_.sceneDepth && depthStable && SceneDepthFilled();
    passGlassDrops_ = passState_.sceneDepth && passRtCount_ == 1 &&
                      (IsSignedNormalized(passRt0Info_.format) || IsSignedNormalized(passRt0ViewFormat_)) && passRt0Info_.samples == 1 &&
                      passRt0Info_.width * kMinScale >= bbWidth_ && passRt0Info_.height * kMinScale >= bbHeight_;
    currentUse_ = nullptr;
    if (depth) {
        auto [it, inserted] = depthUses_.try_emplace(depth.Get());
        DepthUse& u = it->second;
        currentUse_ = &u; // a node of the map: it stays where it is until the map is cleared (EndFrame, Detach)
        if (inserted) u.info = Describe(depth.Get());
        if (!u.withColor && rt0) u.withColor = passRt0Info_.width == u.info.width && passRt0Info_.height == u.info.height;
        if (!u.withColor && rt0) u.rtWidth = passRt0Info_.width, u.rtHeight = passRt0Info_.height;
        // Views (ViewLayout): a G-buffer pass on a view-sized depth cleared since the last one starts a view; the passes on its
        // depth belong to it, and their targets hold its picture.
        const bool viewSized = u.info.samples == 1 && u.info.width * kMinScale >= bbWidth_ && u.info.height * kMinScale >= bbHeight_;
        if (viewSized && passRtCount_ >= 3 && ((currentView_ < 0 && currentOther_ < 0) || viewDepthCleared_)) {
            // (a view of the picture takes a number; a mirror drawn as a deferred view, or a view on a depth not known yet, is
            // followed without one: ViewNumbering)
            const int tag = numbering_.Start(depth.Get());
            if (ViewNumbering::Numbered(tag)) {
                currentView_ = tag;
                viewCount_ = static_cast<UINT>(tag) + 1;
                views_[static_cast<size_t>(tag)] = ViewSeen{depth.Get(), u.info.width, u.info.height};
                currentOther_ = -1;
                currentOtherDepth_ = nullptr;
            } else {
                currentView_ = -1;
                currentOther_ = tag;
                currentOtherDepth_ = depth.Get();
            }
            viewDepthCleared_ = false;
        }
        // (not the passes between a clear of its depth and the next view's G-buffer: the picture the game's drops refract into)
        if (currentView_ >= 0 && !viewDepthCleared_ && depth.Get() == views_[currentView_].depth) {
            passState_.view = currentView_;
            if (rt0) viewTags_[rt0.Get()] = currentView_;
        } else if (currentOther_ >= 0 && !viewDepthCleared_ && depth.Get() == currentOtherDepth_) {
            if (rt0) viewTags_[rt0.Get()] = currentOther_;
        }
    }
    // Only the main view's passes are the main view (its glass replayed, OnDraw's consumers); the others' are side views.
    if (layout_.Multi()) {
        passState_.sideView = passState_.mainView && passState_.view >= 0 && passState_.view != layout_.main;
        passState_.mainView = passState_.mainView && passState_.view == layout_.main;
    }
    if (captureFramesLeft_ > 0) {
        std::string line = std::format("  bind #{}: RT0={}", passCount_ - 1, Name(rt0.Get()));
        for (UINT i = 1; i < n && rtvs; ++i)
            if (rtvs[i]) line += std::format(" RT{}={}", i, Name(ResourceOf(rtvs[i]).Get()));
        line += std::format(" DS={}", Name(depth.Get()));
        Log(std::move(line));
        passes_.push_back(PassSummary{rt0.Get(), depth.Get()});
    }
}

void FrameTracker::OnSetShaderResources(UINT start, UINT count, ID3D11ShaderResourceView* const* srvs) {
    if (captureFramesLeft_ <= 0) return;
    for (UINT i = 0; i < count && start + i < psSrvNames_.size(); ++i)
        psSrvNames_[start + i] = (srvs && srvs[i]) ? Name(ResourceOf(srvs[i]).Get()) : "-";
}

void FrameTracker::OnDrawArgs(const hooks::DrawArgs& args) {
    // Called right after OnAfterDraw for the same draw (passDraws_ already counts it).
    passState_.drawIndex = passDraws_ - 1;
    if (onDraw) onDraw(args, passState_);
}

std::string FrameTracker::ObjectId(const void* object, char prefix) {
    if (!object) return "-";
    const std::uint64_t key = reinterpret_cast<std::uintptr_t>(object) ^ (static_cast<std::uint64_t>(prefix) << 56);
    auto [it, inserted] = ids_.try_emplace(key, nextId_);
    if (inserted) ++nextId_;
    return std::format("{}{}", prefix, it->second);
}

// Pipeline state of the draw just issued (capture only): shaders, blend/depth/raster state, input layout, vertex
// stride and the pixel-shader resources - enough to tell material classes (e.g. the cabin glass) apart.
std::string FrameTracker::DrawStateLine() {
    ID3D11DeviceContext* c = context_;
    if (!c) return {};
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    c->VSGetShader(&vs, nullptr, nullptr);
    c->PSGetShader(&ps, nullptr, nullptr);
    ComPtr<ID3D11BlendState> bs;
    FLOAT bf[4];
    UINT mask = 0;
    c->OMGetBlendState(&bs, bf, &mask);
    ComPtr<ID3D11DepthStencilState> ds;
    UINT stencilRef = 0;
    c->OMGetDepthStencilState(&ds, &stencilRef);
    ComPtr<ID3D11RasterizerState> rs;
    c->RSGetState(&rs);
    ComPtr<ID3D11InputLayout> il;
    c->IAGetInputLayout(&il);
    ID3D11Buffer* vb = nullptr;
    UINT stride = 0, offset = 0;
    c->IAGetVertexBuffers(0, 1, &vb, &stride, &offset);
    if (vb) vb->Release();
    std::string blend = "opaque";
    if (bs) {
        D3D11_BLEND_DESC d;
        bs->GetDesc(&d);
        if (d.RenderTarget[0].BlendEnable)
            blend = std::format("blend {}/{} op{}", static_cast<int>(d.RenderTarget[0].SrcBlend), static_cast<int>(d.RenderTarget[0].DestBlend),
                                static_cast<int>(d.RenderTarget[0].BlendOp));
    }
    std::string depth = "default";
    if (ds) {
        D3D11_DEPTH_STENCIL_DESC d;
        ds->GetDesc(&d);
        depth = std::format("z{}{} f{}{}", d.DepthEnable ? "on" : "off", d.DepthWriteMask ? "+w" : "", static_cast<int>(d.DepthFunc),
                            d.StencilEnable ? std::format(" st{}", stencilRef) : "");
    }
    std::string cull = "back";
    if (rs) {
        D3D11_RASTERIZER_DESC d;
        rs->GetDesc(&d);
        cull = d.CullMode == D3D11_CULL_NONE ? "none" : (d.CullMode == D3D11_CULL_FRONT ? "front" : "back");
    }
    std::string srvs;
    ID3D11ShaderResourceView* views[8] = {};
    c->PSGetShaderResources(0, 8, views);
    for (int i = 0; i < 8; ++i) {
        if (!views[i]) continue;
        ComPtr<ID3D11Resource> r;
        views[i]->GetResource(&r);
        srvs += std::format(" t{}={}", i, Name(r.Get()));
        views[i]->Release();
    }
    // Viewport depth range: some engines draw the cabin into a compressed range to keep it from clipping into the world.
    UINT nvp = 1;
    D3D11_VIEWPORT vp{};
    c->RSGetViewports(&nvp, &vp);
    return std::format("vs={} ps={} {} {} cull {} il={} stride {} vp z[{:.3f},{:.3f}]{}", ObjectId(vs.Get(), 'V'), ObjectId(ps.Get(), 'P'), blend, depth,
                       cull, ObjectId(il.Get(), 'L'), stride, nvp ? vp.MinDepth : -1.0f, nvp ? vp.MaxDepth : -1.0f, srvs);
}

void FrameTracker::SetRainProbe(int frames) {
    probeFramesLeft_ = frames;
    LogInfo("Rain probe: {} frames", frames);
}

// Copies the constants bound to slot 0 of the vertex or pixel shader (the game binds ranges of a ring buffer) as they
// are when this draw runs.
void FrameTracker::ProbeConstants(int kind, bool pixelShader, std::string where) {
    if (kind < 0 || kind >= kProbeKinds || probeTaken_[kind] || !device_ || !context_) return;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> c1;
    if (FAILED(context_->QueryInterface(IID_PPV_ARGS(&c1)))) return;
    Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
    UINT first = 0, num = 0;
    if (pixelShader) c1->PSGetConstantBuffers1(0, 1, buffer.GetAddressOf(), &first, &num);
    else c1->VSGetConstantBuffers1(0, 1, buffer.GetAddressOf(), &first, &num);
    if (!buffer) return;
    ProbeSlot& s = probe_[kind][probeRing_];
    if (s.pending) return;
    if (!s.staging) {
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = kProbeConstants * 16;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->CreateBuffer(&d, nullptr, &s.staging))) return;
    }
    D3D11_BUFFER_DESC bd{};
    buffer->GetDesc(&bd);
    const UINT total = bd.ByteWidth / 16;
    if (num == 0 || first >= total) first = 0, num = total; // bound whole
    const UINT n = std::min({num, total - first, static_cast<UINT>(kProbeConstants)});
    const D3D11_BOX box{first * 16, 0, 0, (first + n) * 16, 1, 1};
    context_->CopySubresourceRegion(s.staging.Get(), 0, 0, 0, 0, buffer.Get(), 0, &box);
    s.first = first;
    s.constants = n;
    s.frame = probeFrame_;
    s.pending = true;
    s.where = std::move(where);
    probeTaken_[kind] = true;
}

void FrameTracker::ReadProbes() {
    for (int k = 0; k < kProbeKinds; ++k)
        for (ProbeSlot& s : probe_[k]) {
            if (!s.pending || probeFrame_ < s.frame + 3) continue;
            D3D11_MAPPED_SUBRESOURCE m;
            if (FAILED(context_->Map(s.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) continue;
            const float* v = static_cast<const float*>(m.pData);
            const std::string name = k < kProbeDrops ? std::format("drop draw {} VS", k) : std::string("windshield simulation PS");
            std::string line = std::format("Rain probe {} (frame {}, constants {}..{}):", name, s.frame, s.first, s.first + s.constants - 1);
            for (UINT c = 0; c < s.constants; ++c)
                line += std::format(" c{} {:.4g} {:.4g} {:.4g} {:.4g} |", c, v[c * 4], v[c * 4 + 1], v[c * 4 + 2], v[c * 4 + 3]);
            // (robustness item 3, measured before used: registers 13 to 16 of the game's drop draw, by the reference plugin's shaders
            // the rows of the cabin's view-to-clip projection - decoded as the structural scan decodes the game's matrices, no aspect
            // check; with the draw's depth and viewport)
            std::string decoded;
            if (k < kProbeDrops) {
                if (s.constants >= 17) {
                    sim::ProjectionInfo pi;
                    if (sim::DecodeProjection(v + 13 * 4, 0.0, pi)) {
                        constexpr double kDeg = 57.29577951308232;
                        decoded = std::format("vertical FOV {:.2f} deg, horizontal {:.2f} deg (aspect {:.4f}), near {:.4f}, far {}, {}, {}",
                                              2.0 * std::atan(pi.tanHalfFovY) * kDeg, 2.0 * std::atan(pi.tanHalfFovX) * kDeg,
                                              pi.tanHalfFovX / pi.tanHalfFovY, pi.nearPlane,
                                              pi.farPlane > 0.0 ? std::format("{:.1f}", pi.farPlane) : std::string("infinite"),
                                              pi.reversedZ ? "reversed Z" : "standard Z", pi.columnMajor ? "column major" : "row major");
                    } else {
                        decoded = "not a projection as the scan reads one";
                    }
                } else {
                    decoded = std::format("only {} constants bound", s.constants);
                }
            }
            context_->Unmap(s.staging.Get(), 0);
            s.pending = false;
            LogInfo("{}", line);
            if (k < kProbeDrops) LogInfo("Rain probe {} c13..c16 (frame {}): {}; {}", name, s.frame, decoded, s.where.empty() ? std::string("-") : s.where);
        }
}

// The game's raindrops on its glass (see SetGameGlassDrops), and the harness's draw skip.
bool FrameTracker::OnBeforeDraw(hooks::DrawKind kind, UINT count, UINT instances) {
    // No separate final pass this frame: the game draws its finished picture straight into the back buffer (no post-processing
    // mod such as snowymoon adding passes of its own; an upscaler's compute pass last) and the HUD on top of it. The water goes
    // in right before the first draw of the HUD there, the first that is not a fullscreen triangle or quad. Without this it was
    // drawn at Present, over the HUD's gauges that lie on the glass.
    const bool fullscreen = (kind == hooks::DrawKind::Draw || kind == hooks::DrawKind::DrawInstanced) && (count == 3 || count == 4) && instances <= 1;
    if (!finalPassFired_ && (forceHudFirstDraw_ || framesWithoutFinalPass_ >= kNoFinalPassFrames) && depthReadyFired_ && backBuffer_ && passRt0_ &&
        passRt0_.Get() == backBuffer_ && !passHasDepth_ && kind != hooks::DrawKind::Dispatch && !fullscreen) {
        finalPassFired_ = true;
        frameHudDraw_ = true;
        if (!hudDrawLogged_) {
            LogInfo("No separate pass before the HUD: the water is drawn into the back buffer before the HUD's first draw");
            hudDrawLogged_ = true;
        }
        if (onBeforeFinalPass) onBeforeFinalPass(passRt0_.Get());
    }
    // (diagnostics, RenderReport: what is drawn into the back buffer once the scene depth was ready - the user interface, and
    // full-screen draws: the game's own final copy, and a layer's effects over the finished picture)
    if (depthReadyFired_ && backBuffer_ && !passHasDepth_ && kind != hooks::DrawKind::Dispatch && passRt0_ && passRt0_.Get() == backBuffer_) {
        if (!fullscreen) ++frameUiDraws_;
        else {
            ++counts_.bbFullscreen;
            ++frameBbFullscreen_;
            if (frameUiDraws_ > 0) ++counts_.bbFullscreenAfterUi;
        }
    }
    // VR (SetVr): the first draw of a pass into an eye texture - a target holding a view's finished picture (a view tag), at least
    // the view's size, no depth bound - that is not a full-screen copy: the eye's interface (six-vertex quads from its own 2880x1800
    // layer, session s177f). The copy that fills the eye texture comes before, in a pass of its own, as a full-screen triangle.
    if (vr_ && onBeforeEyeUi && passRt0_ && passRt0_.Get() != backBuffer_ && !passHasDepth_ && !fullscreen && kind != hooks::DrawKind::Dispatch) {
        const auto tag = viewTags_.find(passRt0_.Get());
        if (tag != viewTags_.end() && tag->second >= 0 && tag->second < static_cast<int>(kMaxViews) && !eyeUiFired_[static_cast<size_t>(tag->second)]) {
            const ViewSeen& seen = views_[static_cast<size_t>(tag->second)];
            if (passRt0Info_.width >= seen.width && passRt0Info_.height >= seen.height) {
                eyeUiFired_[static_cast<size_t>(tag->second)] = true;
                onBeforeEyeUi(tag->second, passRt0_.Get());
            }
        }
    }
    // (any view tagged this frame, numbered or not: with none numbered - the picture's depth made anew without a resize, as a render
    // scale change does - the views without a number must still be followed to the back buffer, or their depth is never learnt
    // and no view takes a number again; found by review, 2026-11-14)
    if (fullscreen && !viewTags_.empty()) FollowViewPicture();
    if (probeFramesLeft_ > 0 && probeFrame_ % 30 == 0 && kind != hooks::DrawKind::Dispatch) {
        // Windshield simulation pass of the game's rain: three targets, the first a small RGBA32F, one fullscreen draw.
        if (passRtCount_ == 3 && passRt0Info_.format == DXGI_FORMAT_R32G32B32A32_FLOAT && passRt0Info_.width <= 512 && count == 3)
            ProbeConstants(kProbeSimulation, true);
    }
    // A draw of the game's raindrops on its glass, in the cabin's depth range (the world range is left alone): in its raindrop
    // pass (a signed-normalised target on the scene depth), or - once that pass has shown its pixel shaders - in any pass. In
    // a session of the user's (2026-11-03/04, Renault Magnum, with and without snowymoon) the pass went unrecognised for 3 to
    // 76 s at a time, starting as the camera zoomed or turned: the game's drops showed - on the Magnum also on its instrument
    // cluster's glass, one of its 4 drop draws - and its blades went unread.
    // Only a pass of the main view (the scene depth, the view's size): the game draws the same drops into other views of its
    // own (a mirror's 256x128 target on another depth, 2026-11-04) - left alone, and never read for the blades: read there,
    // their constants put a ghost wiper turning about the top of the glass and threw the game's camera 0.6 m off.
    bool dropDraw = false;
    const bool viewSized = passState_.sceneDepth && passRt0Info_.width * kMinScale >= bbWidth_ && passRt0Info_.height * kMinScale >= bbHeight_;
    if (context_ && kind != hooks::DrawKind::Dispatch) {
        const void* ps = hooks::CurrentGameState().pixelShader;
        // (known: shown by the raindrop pass earlier in this session, or told by its content from its creation - a digest built in,
        // or learnt on this PC in an earlier session: hooks/shader_hooks.h)
        bool knownShader = hooks::IsRaindropObject(ps);
        for (UINT i = 0; i < dropShaderCount_; ++i) knownShader = knownShader || (ps && dropShaders_[i] == ps);
        // (robustness item 3: the drop pass told by the raindrop shader alone - not by the scene depth already chosen, which made
        // the recognition circular - for the depth bound there: a single signed-normalised target of the view's size on a depth
        // of the same size; the viewport's checks in NoteDropAnchorDraw)
        if (knownShader && passHasDepth_ && !vr_ && currentUse_ && bbWidth_ && bbHeight_ && passRtCount_ == 1 && passRt0Info_.samples == 1 &&
            (IsSignedNormalized(passRt0Info_.format) || IsSignedNormalized(passRt0ViewFormat_)) && passRt0Info_.width * kMinScale >= bbWidth_ &&
            passRt0Info_.height * kMinScale >= bbHeight_ && currentUse_->info.width == passRt0Info_.width && currentUse_->info.height == passRt0Info_.height)
            NoteDropAnchorDraw();
        if (passGlassDrops_ || (knownShader && viewSized)) {
            UINT nvp = 1;
            D3D11_VIEWPORT vp{};
            context_->RSGetViewports(&nvp, &vp);
            dropDraw = nvp && vp.MinDepth >= 0.5f;
        } else if (knownShader && passHasDepth_ && !passState_.sceneDepth && passRt0Info_.width * kMinScale >= bbWidth_ &&
                   passRt0Info_.height * kMinScale >= bbHeight_) {
            // (diagnostics: the drops' shader in the cabin's range on a view-sized target with another depth than the one taken for
            // the scene's - a scene depth taken wrong; the mirrors' small targets do not count)
            UINT nvp = 1;
            D3D11_VIEWPORT vp{};
            context_->RSGetViewports(&nvp, &vp);
            if (nvp && vp.MinDepth >= 0.5f) frameDropOffDepth_ = true;
        }
        if (dropDraw && passGlassDrops_ && ps && !knownShader && dropShaderCount_ < dropShaders_.size()) {
            dropShaders_[dropShaderCount_++] = ps;
            // (the same shader by its content, whatever object it is next time: hooks/shader_hooks.h - nothing depends on it yet)
            hooks::LearnGameShader(ps, sim::GameShader::Raindrops);
        }
        if (dropDraw && passGlassDrops_) hooks::NoteRaindropDraw(ps);
        if (dropDraw && !passGlassDrops_) {
            const std::string where = std::format("RT0 {}x{} {} (view {}), {} targets, depth {}", passRt0Info_.width, passRt0Info_.height,
                                                  FormatName(passRt0Info_.format), FormatName(passRt0ViewFormat_), passRtCount_,
                                                  !passHasDepth_ ? "none" : (passState_.sceneDepth ? "the scene's" : "another"));
            if (dropPassesLogged_.size() < 8 && std::find(dropPassesLogged_.begin(), dropPassesLogged_.end(), where) == dropPassesLogged_.end()) {
                dropPassesLogged_.push_back(where);
                LogInfo("The game's raindrops drawn in a pass not taken for their own ({}): recognised by their pixel shader", where);
            }
        }
    }
    // (the pass's first sixteen; RainSystem::Impl::kGameSlots of them are kept, the rest only counted - a car draws its windshield
    // third or later in some views, and has up to nine panes)
    // (when the picture holds several views, each draws the drops with its own camera: the main view's to onGameGlassDrops, a
    // side view's first four to onViewGlassDrops - ViewLayout)
    const bool mainDrops = InMainView(), sideDrops = !mainDrops && EventView() >= 0 && passDropIndex_ < 4;
    if (dropDraw && passGlassDrops_ && passDropIndex_ < 16 && (mainDrops || sideDrops)) { // the blades: from the game's own raindrop pass only
        // The drop draws: the window frame in the vertex shader's constants.
        if (mainDrops && probeFramesLeft_ > 0 && probeFrame_ % 30 == 0 && passDropIndex_ < static_cast<UINT>(kProbeDrops)) {
            UINT nvp = 1;
            D3D11_VIEWPORT vp{};
            context_->RSGetViewports(&nvp, &vp);
            const TexInfo di = currentUse_ ? currentUse_->info : TexInfo{};
            ProbeConstants(static_cast<int>(passDropIndex_), false,
                           std::format("depth {} ({}x{} {}), the scene depth {}x{}; viewport {:.0f}x{:.0f} at {:.0f},{:.0f}, z {:.2f}..{:.2f}; RT0 {}x{} {}",
                                       passState_.sceneDepth ? "the scene's" : (passHasDepth_ ? "ANOTHER" : "none"), di.width, di.height,
                                       FormatName(di.format), sceneDepthInfo_.width, sceneDepthInfo_.height, vp.Width, vp.Height, vp.TopLeftX,
                                       vp.TopLeftY, vp.MinDepth, vp.MaxDepth, passRt0Info_.width, passRt0Info_.height, FormatName(passRt0Info_.format)));
        }
        Microsoft::WRL::ComPtr<ID3D11DeviceContext1> c1;
        if ((mainDrops ? !!onGameGlassDrops : !!onViewGlassDrops) && SUCCEEDED(context_->QueryInterface(IID_PPV_ARGS(&c1)))) {
            Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
            UINT first = 0, num = 0;
            c1->VSGetConstantBuffers1(0, 1, buffer.GetAddressOf(), &first, &num);
            if (buffer && mainDrops) onGameGlassDrops(passDropIndex_, buffer.Get(), first, num);
            else if (buffer) onViewGlassDrops(EventView(), passDropIndex_, buffer.Get(), first, num);
        }
    }
    if (dropDraw) {
        ++passDropIndex_;
        frameDropSeen_ = true; // (diagnostics: RenderReport)
        if (gameDrops_ != GameDrops::Hide) frameDropKept_ = true;
        else if (!(InMainView() || (hideSideDrops_ && EventView() >= 0))) frameDropOtherView_ = true;
    }
    if (skipPass_ >= 0 && static_cast<int>(passState_.index) == skipPass_ && static_cast<int>(passDraws_) >= skipFirst_ &&
        static_cast<int>(passDraws_) < skipFirst_ + skipCount_) {
        if (captureFramesLeft_ > 0) Log(std::format("    #{} skipped (harness)", passDraws_));
        ++frameDraws_;
        ++passDraws_; // keeps the numbering of the draws after it
        return true;
    }
    // (the other views of a picture of several keep the game's raindrops while their water is not drawn)
    if (gameDrops_ != GameDrops::Hide || !dropDraw || !(InMainView() || (hideSideDrops_ && EventView() >= 0))) return false;
    if (keepGameDrop && keepGameDrop()) return false; // (glass the plugin does not simulate: a bus's passenger windows, switched off)
    if (captureFramesLeft_ > 0) Log(std::format("    #{} left out: the game's raindrops ({} vertices)", passDraws_, count));
    ++hidden_;
    ++frameDraws_;
    ++passDraws_;
    return true;
}

// A draw of the game's raindrops on the view's whole target, in the cabin's depth range: its depth counted for this frame's anchor
// (EndFrame takes the pass with the largest target, then the most such draws).
void FrameTracker::NoteDropAnchorDraw() {
    UINT nvp = 1;
    D3D11_VIEWPORT vp{};
    context_->RSGetViewports(&nvp, &vp);
    if (!nvp || vp.MinDepth < 0.5f || vp.Width + 1.0f < static_cast<float>(passRt0Info_.width) || vp.Height + 1.0f < static_cast<float>(passRt0Info_.height))
        return;
    const void* id = passDepth_.Get();
    for (UINT i = 0; i < anchorSeenCount_; ++i)
        if (anchorSeen_[i].id == id) {
            ++anchorSeen_[i].draws;
            return;
        }
    if (anchorSeenCount_ < anchorSeen_.size()) anchorSeen_[anchorSeenCount_++] = DropAnchorSeen{id, currentUse_->info, passRt0Info_.width * passRt0Info_.height, 1};
}

void FrameTracker::ForgetDropAnchor() {
    anchorSeenCount_ = 0;
    anchorLastId_ = nullptr;
    anchorLastInfo_ = {};
    anchorStreak_ = anchorHeldFrames_ = 0;
    anchorOwnsDepth_ = anchorConfirmLogged_ = false;
}

void FrameTracker::SetDropAnchor(bool on) {
    dropAnchor_ = on;
    if (!on) anchorOwnsDepth_ = false, anchorHeldFrames_ = 0; // (the structural rule decides from the next frame on)
}

void FrameTracker::SetDrawSkip(int pass, int first, int count) {
    skipPass_ = pass;
    skipFirst_ = first;
    skipCount_ = count;
    if (pass >= 0) LogInfo("Draw skip: pass {} draws {}..{} left out", pass, first, first + count - 1);
    else LogInfo("Draw skip off");
}

void FrameTracker::OnAfterDraw(hooks::DrawKind kind, UINT count, UINT instances) {
    ++frameDraws_;
    ++passDraws_;
    if ((kind == hooks::DrawKind::Draw || kind == hooks::DrawKind::DrawInstanced) && (count == 3 || count == 4) && instances <= 1) ++passFullscreen_;
    if (currentUse_) ++currentUse_->draws; // found once when the pass was bound, not at every draw
    if (captureFramesLeft_ > 0) {
        if (passes_.empty()) passes_.push_back(PassSummary{});
        PassSummary& p = passes_.back();
        ++p.draws;
        if (kind == hooks::DrawKind::Draw && (count == 3 || count == 4)) ++p.fullscreenDraws;
        // Passes on the scene depth with a single target (forward / transparent geometry such as the cabin glass) are
        // logged draw by draw with their pipeline state; other passes only by their first draws.
        // Cabin draws (their viewport's depth range starts at 0.5 or above) are logged in detail in every pass on the scene
        // depth, the G-buffer's included: which of them leave the depth unwritten.
        bool cabinDraw = false;
        if (passState_.sceneDepth && kind != hooks::DrawKind::Dispatch) {
            UINT nvp = 1;
            D3D11_VIEWPORT vp{};
            context_->RSGetViewports(&nvp, &vp);
            cabinDraw = nvp > 0 && vp.MinDepth >= 0.5f;
        }
        const bool detailed = passState_.sceneDepth && (passRtCount_ == 1 || cabinDraw) && kind != hooks::DrawKind::Dispatch;
        if (detailed || p.draws <= 2 || kind == hooks::DrawKind::Dispatch) {
            static const char* kinds[] = {"Draw", "DrawIndexed", "DrawInstanced", "DrawIndexedInstanced", "DrawIndirect", "Dispatch"};
            std::string line = std::format("    #{} {} {}x{} ", p.draws - 1, kinds[static_cast<unsigned>(kind)], count, instances);
            if (detailed) {
                line += DrawStateLine();
            } else {
                line += "srv=[";
                for (size_t i = 0; i < psSrvNames_.size(); ++i) line += (i ? ", " : "") + (psSrvNames_[i].empty() ? std::string("-") : psSrvNames_[i]);
                line += "]";
            }
            Log(std::move(line));
        }
    }
}

void FrameTracker::OnClearDepth(ID3D11DepthStencilView* dsv, UINT flags, float depth, UINT8 stencil) {
    if (captureFramesLeft_ > 0) Log(std::format("  clearDS {} flags={} depth={} stencil={}", Name(ResourceOf(dsv).Get()), flags, depth, stencil));
    if (flags & D3D11_CLEAR_DEPTH) { // (a view-sized depth: the next G-buffer pass starts another view, ViewLayout)
        ComPtr<ID3D11Resource> r = ResourceOf(dsv);
        const TexInfo di = Describe(r.Get());
        if (di.samples == 1 && di.width * kMinScale >= bbWidth_ && di.height * kMinScale >= bbHeight_) viewDepthCleared_ = true;
    }
    if (sceneDepthId_ && (flags & D3D11_CLEAR_DEPTH) && ResourceOf(dsv).Get() == sceneDepthId_) sceneDepthClear_ = depth;
    // The scene depth cleared after the depth-ready event: what was captured belonged to another view; the main view's
    // depth comes next.
    if (depthReadyFired_ && sceneDepthId_ && (flags & D3D11_CLEAR_DEPTH) && ResourceOf(dsv).Get() == sceneDepthId_) {
        depthReadyFired_ = false;
        ++counts_.clearsAfterReady;
        frameCleared_ = true;
        if (captureFramesLeft_ > 0) Log("  -- scene depth ready re-armed");
    }
}

void FrameTracker::OnClearRenderTarget(ID3D11RenderTargetView* rtv, const FLOAT c[4]) {
    if (captureFramesLeft_ > 0)
        Log(std::format("  clearRT {} ({:.2f},{:.2f},{:.2f},{:.2f})", Name(ResourceOf(rtv).Get()), c[0], c[1], c[2], c[3]));
}

void FrameTracker::OnAfterCopy(ID3D11Resource* dst, ID3D11Resource* src) {
    if (captureFramesLeft_ > 0) Log(std::format("  copy {} <- {}", Name(dst), Name(src)));
    // The game copies its own depth once the G-buffer is complete: the earliest reliable moment to grab it.
    if (!depthReadyFired_ && HasSceneDepth() && SceneDepthFilled() && src == sceneDepthId_) {
        depthReadyFired_ = true;
        if (frameReadyBy_ == 0) frameReadyBy_ = 2;
        if (captureFramesLeft_ > 0) Log("  -- scene depth ready (game copy)");
        DepthReady(src);
    } else if (depthReadyFired_ && src && src == sceneDepthId_) {
        ++counts_.copiesAfterReady; // (another copy of it once taken: a layer's, such as ReShade's depth add-on)
        frameCopied_ = true;
        // Taken at a pass end before: the game's own copy, later in the frame, has the whole scene - taken again there, once.
        if (frameReadyBy_ == 1 && !retakenAtCopy_ && HasSceneDepth() && SceneDepthFilled()) {
            retakenAtCopy_ = true;
            if (!retakeLogged_) {
                retakeLogged_ = true;
                LogInfo("Scene depth: a pass end came before the game's own copy of its depth (another layer's pass, such as TM True Realism's): "
                        "the depth is taken again at the game's copy, where the whole scene is in it");
            }
            if (captureFramesLeft_ > 0) Log("  -- scene depth taken again (game copy after a pass end)");
            DepthReady(src);
        }
    }
}

// The game throws the scene depth away once it is done with it (ETS2 1.61, 2026-11-04, Renault Magnum: whole at the transparent
// pass's last draw, garbage over most of the screen at the next pass). The last moment it is whole: taken before the discard.
void FrameTracker::OnBeforeDiscard(ID3D11Resource* resource) {
    if (captureFramesLeft_ > 0) Log(std::format("  discard {}", Name(resource)));
    if (!depthReadyFired_ && HasSceneDepth() && SceneDepthFilled() && resource == sceneDepthId_) {
        depthReadyFired_ = true;
        if (frameReadyBy_ == 0) frameReadyBy_ = 3;
        if (captureFramesLeft_ > 0) Log("  -- scene depth ready (before the game's discard)");
        if (!discardLogged_) {
            LogInfo("The game discards its scene depth after its last pass on it: the depth is taken right before");
            discardLogged_ = true;
        }
        DepthReady(resource);
    }
}

void FrameTracker::RequestCapture(int frames, const std::filesystem::path& file) {
    captureFile_ = file;
    captureLines_.clear();
    passes_.clear();
    captureFramesLeft_ = frames;
    hooks::SetShaderResourceReporting(frames > 0);
    LogInfo("Capturing the structure of the next {} frames to {}", frames, file.string());
}

void FrameTracker::EndFrame() {
    if (probeFramesLeft_ > 0 || probeFrame_ % 30 != 0) {
        ReadProbes();
        if (probeFramesLeft_ > 0 && --probeFramesLeft_ == 0) LogInfo("Rain probe finished");
    }
    if (probeFrame_ % 30 == 0) {
        for (bool& t : probeTaken_) t = false;
        probeRing_ = (probeRing_ + 1) % kProbeRing;
    }
    ++probeFrame_;
    // Scene depth (see ChooseSceneDepth). The result is only published after it has been stable for kStableFrames (loading
    // screens and resolution changes recreate these buffers).
    // The raindrop draw's depth (robustness item 3, ResolveDropAnchor): the frame's drop pass with the largest target - the main
    // view's, not a mirror's - then the most drop draws; only in a picture of one view (in one of several, only the main view's
    // depth), never in VR, and only a depth this frame bound as the structural rule sees its candidates.
    // (review 2026-11-16: in a picture of several views only the main view's passes are looked at - picking the largest first
    // dropped the main view's when a side view rendered larger; and the anchor must be the depth of the frame's last G-buffer,
    // the main view's: in a frame where the cabin draws no drops but a deferred mirror's 1024x512 view does, the mirror's depth
    // would otherwise be taken at once)
    const DropAnchorSeen* anchor = nullptr;
    for (UINT i = 0; i < anchorSeenCount_; ++i) {
        const DropAnchorSeen& a = anchorSeen_[i];
        if (layout_.Multi() && a.id != mainDepth_) continue;
        if (!anchor || a.area > anchor->area || (a.area == anchor->area && a.draws > anchor->draws)) anchor = &a;
    }
    if (anchor && (vr_ || bbWidth_ == 0 || bbHeight_ == 0 || (!layout_.Multi() && multiViewQuiet_ < 60) ||
                   (lastGbufferDepth_ != nullptr && anchor->id != lastGbufferDepth_)))
        anchor = nullptr;
    if (anchor) {
        const auto it = depthUses_.find(anchor->id);
        if (it == depthUses_.end() || !SameTexture(it->second.info, anchor->info)) anchor = nullptr;
    }
    depthCandidates_.clear();
    depthCandidateIds_.clear();
    for (const auto& [key, u] : depthUses_) {
        depthCandidates_.push_back(DepthCandidate{u.info.width, u.info.height, u.info.samples, u.draws, u.withColor, key == lastGbufferDepth_,
                                                  key == sceneDepthId_ && SameTexture(u.info, sceneDepthInfo_), layout_.Multi() && key == mainDepth_});
        // (tests, `override depthwrong 1`: the structural rule is denied the raindrop draw's depth, as on a PC where it takes another)
        if (forceDepthWrong_ && anchor && key == anchor->id) depthCandidates_.back().draws = 0;
        depthCandidateIds_.push_back(key);
    }
    const int choice = ChooseSceneDepth(depthCandidates_, bbWidth_, bbHeight_, kMinScale);
    // (diagnostics: a switch or a loss logged at once - the line above comes only once a choice held kStableFrames frames, so a
    // choice going to and fro never showed; at most one line per 5 s, with the ones left out counted)
    const auto depthLine = [&](std::string text) {
        const double now = NowSeconds();
        if (now - depthLineAt_ < 5.0) {
            ++depthLinesSkipped_;
            return;
        }
        std::vector<std::size_t> order(depthCandidates_.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return depthCandidates_[a].draws > depthCandidates_[b].draws; });
        std::string list;
        for (std::size_t k = 0; k < order.size() && k < 5; ++k) {
            const DepthCandidate& d = depthCandidates_[order[k]];
            list += std::format(" [{}x{}{} {} draws{}{}{}]", d.width, d.height, d.samples > 1 ? std::format(" x{}", d.samples) : std::string(), d.draws,
                                d.withColor ? "" : ", no color target of its size", d.lastGbuffer ? ", the last G-buffer" : "", d.mainView ? ", the main view" : "");
        }
        LogInfo("{}; this frame's depth buffers:{}{}", text, list,
                depthLinesSkipped_ ? std::format(" ({} more switches since the last such line)", depthLinesSkipped_) : std::string());
        depthLineAt_ = now;
        depthLinesSkipped_ = 0;
    };
    const bool anchorSame = anchor && anchor->id == anchorLastId_ && SameTexture(anchor->info, anchorLastInfo_);
    anchorStreak_ = anchor ? (anchorSame ? std::min(anchorStreak_ + 1, 1 << 20) : 1) : 0;
    anchorLastId_ = anchor ? anchor->id : nullptr;
    anchorLastInfo_ = anchor ? anchor->info : TexInfo{};
    const auto inUse = sceneDepthId_ ? depthUses_.find(sceneDepthId_) : depthUses_.end();
    const bool currentPresent = inUse != depthUses_.end() && SameTexture(inUse->second.info, sceneDepthInfo_);
    const DropAnchorAction anchorAction =
        ResolveDropAnchor(DropAnchorInput{anchor != nullptr, anchorStreak_, anchor && anchor->id == sceneDepthId_ && SameTexture(anchor->info, sceneDepthInfo_),
                                          HasSceneDepth(), currentPresent},
                          kAnchorStreak);
    if (anchor) {
        ++counts_.anchorFrames;
        ++anchorTotals_.frames;
        if (choice < 0 || depthCandidateIds_[choice] != anchor->id) {
            ++counts_.anchorDiffers;
            ++anchorTotals_.differs;
        }
    }
    // (whether the anchor's depth had the frame's last G-buffer: SceneDepthFilled for the next frame, after a switch to it)
    const bool anchorHadGbuffer = anchor && lastGbufferDepth_ == anchor->id;
    bool anchorApplied = false, anchorSwitched = false;
    if (dropAnchor_ && anchor && anchorAction == DropAnchorAction::Agree) {
        if (stableFrames_ < kStableFrames) {
            stableFrames_ = kStableFrames;
            if (!anchorConfirmLogged_) {
                LogInfo("Scene depth confirmed by the game's raindrop draw: {}x{} {} (usable at once)", sceneDepthInfo_.width, sceneDepthInfo_.height,
                        FormatName(sceneDepthInfo_.format));
                anchorConfirmLogged_ = true;
            }
        }
        anchorOwnsDepth_ = anchorApplied = true;
        anchorHeldFrames_ = 0;
    } else if (dropAnchor_ && anchor && anchorAction == DropAnchorAction::Adopt) {
        const bool hadOne = sceneDepthId_ != nullptr;
        const TexInfo before = sceneDepthInfo_;
        sceneDepthId_ = anchor->id;
        sceneDepthInfo_ = anchor->info;
        stableFrames_ = kStableFrames;
        sceneDepthClear_ = -1.0f; // (the old depth's clear value told nothing of this one)
        ++counts_.anchorTaken;
        ++anchorTotals_.taken;
        if (hadOne) {
            ++counts_.depthSwitches;
            frameDepthSwitched_ = true;
        }
        const std::string was = choice < 0 ? std::string("none passes its tests")
                                           : std::format("{}x{} {}", depthCandidates_[choice].width, depthCandidates_[choice].height,
                                                         depthCandidateIds_[choice] == anchor->id ? "(the same)" : "(another)");
        // (always logged, not under the 5-s rule of the structural switches: it is rare, and the depth in use must be named)
        LogInfo("Scene depth taken from the game's raindrop draw: {}x{} {} ({} drop draws{}; the structural choice: {})", sceneDepthInfo_.width,
                sceneDepthInfo_.height, FormatName(sceneDepthInfo_.format), anchor->draws,
                hadOne ? std::format(", was {}x{}", before.width, before.height) : std::string(), was);
        anchorOwnsDepth_ = anchorApplied = anchorSwitched = true;
        anchorHeldFrames_ = 0;
    } else if (dropAnchor_ && !anchor && anchorOwnsDepth_ && currentPresent && ++anchorHeldFrames_ <= kAnchorHold) {
        // (the anchor's depth still bound in a frame without the raindrop pass - the camera turned away, a pause: kept, while bound)
        ++counts_.anchorHeld;
        ++anchorTotals_.held;
        anchorApplied = true;
    }
    if (anchorApplied) {
        // (the raindrop draw's depth decided this frame: the structural rule only counted)
    } else if (choice < 0) {
        anchorOwnsDepth_ = false;
        if (sceneDepthId_) {
            ++counts_.depthLost;
            frameDepthLost_ = true;
            depthLine(std::format("Scene depth lost: none of this frame's {} depth buffers passes the tests (back buffer {}x{})", depthCandidates_.size(),
                                  bbWidth_, bbHeight_));
        }
        sceneDepthId_ = nullptr;
        stableFrames_ = 0;
    } else if (const DepthCandidate& c = depthCandidates_[choice]; c.current) {
        anchorOwnsDepth_ = false; // (the structural rule decides this frame: a hold that ran out, or an anchor still waiting)
        stableFrames_ = std::min(stableFrames_ + 1, 1 << 20);
        if (stableFrames_ == kStableFrames)
            LogInfo("Scene depth: {}x{} {} ({} draws/frame{})", sceneDepthInfo_.width, sceneDepthInfo_.height, FormatName(sceneDepthInfo_.format), c.draws,
                    c.lastGbuffer ? ", the last deferred view" : "");
    } else {
        const bool hadOne = sceneDepthId_ != nullptr;
        const TexInfo before = sceneDepthInfo_;
        sceneDepthId_ = depthCandidateIds_[choice];
        sceneDepthInfo_ = depthUses_.at(sceneDepthId_).info;
        stableFrames_ = 1;
        anchorOwnsDepth_ = false;
        if (hadOne) {
            ++counts_.depthSwitches;
            frameDepthSwitched_ = true;
            depthLine(std::format("Scene depth switch: {}x{} -> {}x{} {} ({} draws, {})", before.width, before.height, sceneDepthInfo_.width,
                                  sceneDepthInfo_.height, FormatName(sceneDepthInfo_.format), c.draws,
                                  c.mainView ? "the main view of several" : (c.lastGbuffer ? "the last deferred view" : "the most draws")));
        }
    }
    // No scene depth for a while (the water is not drawn without it): the depth buffers of a frame, so that the log tells
    // why (multisampled, smaller than half the output, never bound with a color target of its size, or a choice that does
    // not settle). Frames without any depth buffer (loading screens) are not reported, and the report comes again when the
    // buffers change - from the menus to the cab - so the frames the water wanted to be drawn in are the ones described.
    framesWithoutDepth_ = HasSceneDepth() ? 0 : std::min(framesWithoutDepth_ + 1, 1 << 30);
    if (framesWithoutDepth_ == 0) noDepthReported_.clear();
    if (framesWithoutDepth_ >= kNoDepthReport && framesWithoutDepth_ % 60 == 0 && bbWidth_ && !depthUses_.empty()) {
        std::vector<std::pair<const void*, const DepthUse*>> uses;
        for (const auto& [key, u] : depthUses_) uses.emplace_back(key, &u);
        std::sort(uses.begin(), uses.end(), [](const auto& a, const auto& b) { return a.second->draws > b.second->draws; });
        std::string signature, list;
        for (size_t i = 0; i < uses.size() && i < 4; ++i) {
            const DepthUse& u = *uses[i].second;
            signature += std::format("{}x{}:{}:{}:{};", u.info.width, u.info.height, static_cast<unsigned>(u.info.format), u.info.samples, u.withColor);
            const std::string color = u.withColor ? std::string("with a color target of its size")
                                      : u.rtWidth ? std::format("color target {}x{} only", u.rtWidth, u.rtHeight)
                                                  : std::string("depth only");
            list += std::format(" [{}{}x{} {} x{}, {} draws, {}]", uses[i].first == sceneDepthId_ ? "candidate: " : "", u.info.width, u.info.height,
                                FormatName(u.info.format), u.info.samples, u.draws, color);
        }
        const std::uint64_t since = frameIndex_ - noDepthReportFrame_;
        if ((signature != noDepthReported_ && since >= std::uint64_t{kNoDepthReport}) || since >= std::uint64_t{kNoDepthRepeat}) {
            noDepthReported_ = signature;
            noDepthReportFrame_ = frameIndex_;
            LogInfo("No scene depth identified for {} frames (back buffer {}x{}; candidate settled {} of {} frames); {} depth buffers this frame:{}",
                    framesWithoutDepth_, bbWidth_, bbHeight_, stableFrames_, kStableFrames, uses.size(), list);
        }
    }

    PublishViews();
    // (the views that reached the back buffer this frame, voted for or not: the 5 voting frames of a new multi-view picture count)
    multiViewQuiet_ = viewsOnScreen_ >= 2 ? 0 : std::min(multiViewQuiet_ + 1, 1u << 30);
    anchorSeenCount_ = 0;
    lastDraws_ = frameDraws_;
    lastPassCount_ = passCount_;
    frameDraws_ = 0;
    passCount_ = 0;
    currentDepth_ = nullptr;
    passRt0_.Reset();
    passDepth_.Reset();
    passRt0Info_ = {};
    passHasDepth_ = false;
    passDraws_ = passFullscreen_ = 0;
    passDropIndex_ = 0;
    // The fallback before the HUD's first draw only once frames have gone by without the separate final pass: it must never
    // take the place of that pass in a frame that has one, nor fire in a frame before that pass is reached.
    framesWithoutFinalPass_ = finalPassSeen_ ? 0 : std::min(framesWithoutFinalPass_ + 1, 100000);
    finalPassSeen_ = false;
    depthReadyFired_ = finalPassFired_ = false;
    lastFrameGbuffer_ = gbufferSeen_;
    // (just switched to the raindrop draw's depth: gbufferSeen_ was counted on the old depth - whether the new one had the frame's
    // last G-buffer tells SceneDepthFilled for the next frame instead, as the 30-frame wait did by passing)
    if (anchorSwitched) lastFrameGbuffer_ = anchorHadGbuffer;
    gbufferSeen_ = false;
    lastGbufferDepth_ = nullptr;
    passGlassDrops_ = false;
    // The game's raindrops hidden or not: a line when that changes, at most one per 10 s (a player's log of 2026-11-12 held dozens
    // in 16 s); the frames and the reasons in RenderReport.
    if ((hidden_ > 0) != (lastHidden_ > 0)) {
        ++counts_.dropSwitches;
        const double now = NowSeconds();
        if (now - dropLineAt_ >= 10.0) {
            const std::string skipped = dropLinesSkipped_ ? std::format(" ({} more changes since the last such line)", dropLinesSkipped_) : std::string();
            if (hidden_ > 0) LogInfo("The game's raindrops on its glass are hidden ({} draws per frame){}", hidden_, skipped);
            else LogInfo("The game's raindrops on its glass are no longer hidden{}", skipped);
            dropLineAt_ = now;
            dropLinesSkipped_ = 0;
        } else {
            ++dropLinesSkipped_;
        }
    }
    // (diagnostics: this frame in RenderReport's counts)
    ++counts_.frames;
    if (framesWithoutFinalPass_ == 0) ++counts_.waterFinalPass; // (finalPassSeen_ is already reset above: this is it)
    else if (frameHudDraw_) ++counts_.waterHudDraw;
    else ++counts_.waterNeither;
    if (frameReadyBy_ == 1) ++counts_.readyPassEnd;
    else if (frameReadyBy_ == 2) ++counts_.readyCopy;
    else if (frameReadyBy_ == 3) ++counts_.readyDiscard;
    else ++counts_.readyNone;
    if (!HasSceneDepth()) ++counts_.noDepth;
    if (hidden_ > 0) ++counts_.dropsHidden;
    else if (frameDropKept_) ++counts_.dropsKept;
    else if (frameDropOtherView_) ++counts_.dropsOtherView;
    else if (frameDropOffDepth_) ++counts_.dropsOffDepth;
    else ++counts_.dropsNone;
    if (frameUiDraws_ > 0) ++counts_.uiFrames;
    else ++counts_.noUiFrames;
    {
        FrameSummary& f = lastSummary_; // (the flight recorder's record of this frame)
        f.waterPoint = framesWithoutFinalPass_ == 0 ? 1 : (frameHudDraw_ ? 2 : 0);
        f.readyBy = static_cast<std::uint8_t>(frameReadyBy_);
        f.drops = hidden_ > 0 ? 0 : (frameDropKept_ ? 1 : (frameDropOtherView_ ? 2 : (frameDropOffDepth_ ? 3 : 4)));
        f.uiDraws = static_cast<std::uint8_t>(std::min<UINT>(frameUiDraws_, 255));
        f.bbFullscreen = static_cast<std::uint8_t>(std::min<UINT>(frameBbFullscreen_, 255));
        f.depthSwitched = frameDepthSwitched_;
        f.depthLost = frameDepthLost_;
        f.depthStable = HasSceneDepth();
        f.copiedAfterReady = frameCopied_;
        f.clearedAfterReady = frameCleared_;
        f.depthW = static_cast<std::uint16_t>(sceneDepthId_ ? std::min<UINT>(sceneDepthInfo_.width, 65535) : 0);
        f.depthH = static_cast<std::uint16_t>(sceneDepthId_ ? std::min<UINT>(sceneDepthInfo_.height, 65535) : 0);
    }
    frameReadyBy_ = 0;
    retakenAtCopy_ = false;
    frameHudDraw_ = frameDropSeen_ = frameDropKept_ = frameDropOtherView_ = frameDropOffDepth_ = false;
    frameDepthSwitched_ = frameDepthLost_ = frameCopied_ = frameCleared_ = false;
    frameUiDraws_ = frameBbFullscreen_ = 0;
    lastHidden_ = hidden_;
    hidden_ = 0;
    ++frameIndex_;

    if (captureFramesLeft_ > 0) {
        Log(std::format("== end of frame {} : {} passes, {} draws, scene depth {}x{} {} (stable {} frames)", frameIndex_, lastPassCount_,
                        lastDraws_, sceneDepthInfo_.width, sceneDepthInfo_.height, FormatName(sceneDepthInfo_.format), stableFrames_));
        passes_.clear();
        if (--captureFramesLeft_ == 0) {
            hooks::SetShaderResourceReporting(false);
            std::ofstream out(captureFile_, std::ios::trunc);
            out << "RealisticRain frame-structure capture\nback buffer: " << bbWidth_ << "x" << bbHeight_ << "\n";
            for (const auto& l : captureLines_) out << l << "\n";
            captureLines_.clear();
            LogInfo("Frame structure written to {}", captureFile_.string());
        } else {
            Log(std::format("== frame {} begins", frameIndex_ + 1));
        }
    }
    depthUses_.clear();
    currentUse_ = nullptr;
}

// A full-screen draw (OnBeforeDraw): a view's picture read through its first shader resource goes on into the draw's target (the
// tonemap, an upscale); drawn into the back buffer, the viewport is where that view lies in the picture.
void FrameTracker::FollowViewPicture() {
    if (!context_ || !passRt0_) return;
    ID3D11ShaderResourceView* srv = nullptr;
    context_->PSGetShaderResources(0, 1, &srv);
    if (!srv) return;
    ComPtr<ID3D11Resource> r;
    srv->GetResource(&r);
    srv->Release();
    const auto it = viewTags_.find(r.Get());
    if (it == viewTags_.end()) return;
    const int v = it->second;
    if (passRt0_.Get() == backBuffer_) {
        UINT nvp = 1;
        D3D11_VIEWPORT vp{};
        context_->RSGetViewports(&nvp, &vp);
        if (nvp == 0 || vp.Width < 1.0f || vp.Height < 1.0f) return;
        D3D11_RECT rect{static_cast<LONG>(vp.TopLeftX + 0.5f), static_cast<LONG>(vp.TopLeftY + 0.5f), static_cast<LONG>(vp.TopLeftX + vp.Width + 0.5f),
                        static_cast<LONG>(vp.TopLeftY + vp.Height + 0.5f)};
        // (the game's mode 4 draws each view over the whole viewport and cuts it with the scissor: ETS2 1.62, session s167c -
        // the left view to (0,0)-(640,1080) of a 1920x1080 picture, its shader told the same rectangle)
        ComPtr<ID3D11RasterizerState> rs;
        context_->RSGetState(&rs);
        D3D11_RASTERIZER_DESC rd{};
        if (rs) rs->GetDesc(&rd);
        if (rs && rd.ScissorEnable) {
            UINT nsc = 1;
            D3D11_RECT sc{};
            context_->RSGetScissorRects(&nsc, &sc);
            if (nsc > 0) rect = D3D11_RECT{std::max(rect.left, sc.left), std::max(rect.top, sc.top), std::min(rect.right, sc.right), std::min(rect.bottom, sc.bottom)};
        }
        if (rect.right - rect.left < 1 || rect.bottom - rect.top < 1) return;
        numbering_.Reached(v);
        // (a view without a number this frame: its depth is one of the picture's from the next frame on)
        if (!ViewNumbering::Numbered(v) || static_cast<UINT>(v) >= viewCount_) return;
        ViewSeen& s = views_[v];
        s.rect = rect;
        s.rectKnown = true;
        if (captureFramesLeft_ > 0) LogPlacement(v, vp);
    } else if (!passHasDepth_) {
        viewTags_[passRt0_.Get()] = v;
    }
}

FrameTracker::ViewLayout FrameTracker::CurrentViews() const {
    ViewLayout l = layout_;
    if (!layout_.Multi()) return l;
    l.count = viewCount_;
    for (UINT v = 0; v < kMaxViews; ++v)
        l.views[v] = v < viewCount_ ? ViewPlace{views_[v].rect, views_[v].width, views_[v].height, views_[v].rectKnown} : ViewPlace{};
    return l;
}

void FrameTracker::DepthReady(ID3D11Resource* depth) {
    if (InMainView()) {
        if (onSceneDepthReady) onSceneDepthReady(depth);
    } else if (EventView() >= 0 && onViewDepthReady) {
        onViewDepthReady(EventView(), depth);
    }
}

// Frame capture: how a view's picture is placed in the back buffer - the viewport, the scissor and the first constants of the
// vertex and pixel shaders' slot 0 (read at once: capture frames only).
void FrameTracker::LogPlacement(int view, const D3D11_VIEWPORT& vp) {
    UINT nsc = 1;
    D3D11_RECT sc{};
    context_->RSGetScissorRects(&nsc, &sc);
    ComPtr<ID3D11RasterizerState> rs;
    context_->RSGetState(&rs);
    D3D11_RASTERIZER_DESC rd{};
    if (rs) rs->GetDesc(&rd);
    std::string line = std::format("  view {} picture to the back buffer: viewport ({:.0f},{:.0f} {:.0f}x{:.0f}), scissor {} ({},{})-({},{})", view, vp.TopLeftX,
                                   vp.TopLeftY, vp.Width, vp.Height, rs && rd.ScissorEnable ? "on" : "off", sc.left, sc.top, sc.right, sc.bottom);
    ComPtr<ID3D11DeviceContext1> c1;
    if (device_ && SUCCEEDED(context_->QueryInterface(IID_PPV_ARGS(&c1))))
        for (int stage = 0; stage < 2; ++stage) {
            ComPtr<ID3D11Buffer> buffer;
            UINT first = 0, num = 0;
            if (stage == 0) c1->VSGetConstantBuffers1(0, 1, buffer.GetAddressOf(), &first, &num);
            else c1->PSGetConstantBuffers1(0, 1, buffer.GetAddressOf(), &first, &num);
            if (!buffer) continue;
            D3D11_BUFFER_DESC bd{};
            buffer->GetDesc(&bd);
            const UINT total = bd.ByteWidth / 16;
            if (num == 0 || first >= total) first = 0, num = total;
            const UINT n = std::min({num, total - first, 6u});
            if (n == 0) continue;
            D3D11_BUFFER_DESC sd{};
            sd.ByteWidth = n * 16;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Buffer> staging;
            if (FAILED(device_->CreateBuffer(&sd, nullptr, &staging))) continue;
            const D3D11_BOX box{first * 16, 0, 0, (first + n) * 16, 1, 1};
            context_->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, buffer.Get(), 0, &box);
            D3D11_MAPPED_SUBRESOURCE m;
            if (FAILED(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) continue;
            const float* f = static_cast<const float*>(m.pData);
            line += stage == 0 ? " | VS c0:" : " | PS c0:";
            for (UINT c = 0; c < n; ++c) line += std::format(" ({:.4g} {:.4g} {:.4g} {:.4g})", f[c * 4], f[c * 4 + 1], f[c * 4 + 2], f[c * 4 + 3]);
            context_->Unmap(staging.Get(), 0);
        }
    Log(line);
}

// EndFrame: the views that reached the back buffer this frame, and the main one - the one whose rectangle lies nearest the
// picture's middle, taken after five frames in a row (a frame without a view's copy, a loading screen, changes nothing at once).
void FrameTracker::PublishViews() {
    UINT onScreen = 0;
    int best = -1;
    double bestDistance = 1e300;
    for (UINT v = 0; v < viewCount_; ++v) {
        if (!views_[v].rectKnown) continue;
        ++onScreen;
        const D3D11_RECT& r = views_[v].rect;
        const double dx = 0.5 * (r.left + r.right) - 0.5 * bbWidth_, dy = 0.5 * (r.top + r.bottom) - 0.5 * bbHeight_;
        // (two views as near, as two monitors' are: the one rendered last - the middle one of three is rendered last too)
        if (dx * dx + dy * dy <= bestDistance + 1.0) {
            bestDistance = dx * dx + dy * dy;
            best = static_cast<int>(v);
        }
    }
    viewsOnScreen_ = onScreen;
    if (onScreen >= 2 && best >= 0) {
        if (best == mainCandidate_) ++mainVotes_;
        else mainCandidate_ = best, mainVotes_ = 1;
        if (mainVotes_ >= 5 || layout_.main == best) {
            layout_.main = best;
            layout_.screenViews = onScreen;
            layout_.rect = views_[best].rect;
            layout_.renderWidth = views_[best].width;
            layout_.renderHeight = views_[best].height;
            mainDepth_ = views_[best].depth;
            layout_.count = viewCount_;
            for (UINT v = 0; v < kMaxViews; ++v)
                layout_.views[v] = v < viewCount_ ? ViewPlace{views_[v].rect, views_[v].width, views_[v].height, views_[v].rectKnown} : ViewPlace{};
        }
    } else {
        mainCandidate_ = -1;
        mainVotes_ = 0;
        layout_ = ViewLayout{};
        layout_.screenViews = onScreen;
        mainDepth_ = nullptr;
    }
    const std::string signature = layout_.Multi() ? std::format("{} {} {} {} {} {} {}x{}", layout_.screenViews, layout_.main, layout_.rect.left, layout_.rect.top,
                                                                layout_.rect.right, layout_.rect.bottom, layout_.renderWidth, layout_.renderHeight)
                                                  : std::string();
    if (signature != layoutLogged_ && (layout_.Multi() || !layoutLogged_.empty())) {
        if (layout_.Multi())
            LogInfo("The game draws its picture as {} views side by side (a multi-monitor mode): the main one, in the middle, {}x{} at ({}, {}) of the "
                    "{}x{} picture, rendered at {}x{}; the water is drawn in each view, the side ones as soon as their cameras' turns are read",
                    layout_.screenViews, layout_.rect.right - layout_.rect.left, layout_.rect.bottom - layout_.rect.top, layout_.rect.left, layout_.rect.top,
                    bbWidth_, bbHeight_, layout_.renderWidth, layout_.renderHeight);
        else
            LogInfo("The game's picture is a single view again");
        layoutLogged_ = signature;
    }
    numbering_.EndFrame();
    if (numbering_.LastOthers() + numbering_.LastUnfollowed() > othersLogged_) {
        othersLogged_ = numbering_.LastOthers() + numbering_.LastUnfollowed();
        LogInfo("Deferred views besides the picture's own: {} in a frame (mirrors the game draws as whole views at a high mirror quality, or a view on a "
                "depth not seen before; {} of them not followed); they take no view number - {} view(s) numbered in that frame, the picture's views "
                "known by {} depth buffer(s)",
                othersLogged_, numbering_.LastUnfollowed(), numbering_.LastNumbered(), numbering_.ScreenDepths());
    }
    views_ = {};
    viewCount_ = 0;
    currentView_ = -1;
    currentOther_ = -1;
    currentOtherDepth_ = nullptr;
    viewDepthCleared_ = true;
    viewTags_.clear();
    eyeUiFired_.fill(false);
}

void FrameTracker::RenderCounts::Add(const RenderCounts& o) {
    frames += o.frames;
    waterFinalPass += o.waterFinalPass;
    waterHudDraw += o.waterHudDraw;
    waterNeither += o.waterNeither;
    readyPassEnd += o.readyPassEnd;
    readyCopy += o.readyCopy;
    readyDiscard += o.readyDiscard;
    readyNone += o.readyNone;
    copiesAfterReady += o.copiesAfterReady;
    clearsAfterReady += o.clearsAfterReady;
    noDepth += o.noDepth;
    depthSwitches += o.depthSwitches;
    depthLost += o.depthLost;
    anchorFrames += o.anchorFrames;
    anchorDiffers += o.anchorDiffers;
    anchorTaken += o.anchorTaken;
    anchorHeld += o.anchorHeld;
    dropsHidden += o.dropsHidden;
    dropsKept += o.dropsKept;
    dropsOtherView += o.dropsOtherView;
    dropsOffDepth += o.dropsOffDepth;
    dropsNone += o.dropsNone;
    dropSwitches += o.dropSwitches;
    uiFrames += o.uiFrames;
    noUiFrames += o.noUiFrames;
    bbFullscreen += o.bbFullscreen;
    bbFullscreenAfterUi += o.bbFullscreenAfterUi;
}

std::string FrameTracker::FormatCounts(const RenderCounts& c) {
    // (a part only where it has frames: a quiet log reads at a glance; the order of the parts never changes)
    std::string s = std::format("in {} frames:", c.frames);
    auto part = [&](const char* label, std::uint64_t n) {
        if (n) s += std::format(" {} {},", label, n);
    };
    s += " water in";
    part("at the separate final pass", c.waterFinalPass);
    part("before the HUD's first draw", c.waterHudDraw);
    part("at Present (no point in the frame)", c.waterNeither);
    s += " scene depth ready";
    part("at a pass end", c.readyPassEnd);
    part("at the game's copy", c.readyCopy);
    part("before the game's discard", c.readyDiscard);
    part("never", c.readyNone);
    part("copied again after that", c.copiesAfterReady);
    part("cleared again after that", c.clearsAfterReady);
    part("no scene depth", c.noDepth);
    part("scene depth switches", c.depthSwitches);
    part("scene depth lost", c.depthLost);
    if (c.anchorFrames || c.anchorHeld || c.anchorTaken) {
        s += " the raindrop draw's depth";
        part("seen", c.anchorFrames);
        part("other than the structural choice", c.anchorDiffers);
        part("taken over it", c.anchorTaken);
        part("kept without the draw", c.anchorHeld);
    }
    s += " the game's raindrops";
    part("hidden", c.dropsHidden);
    part("kept by the setting", c.dropsKept);
    part("kept in another view", c.dropsOtherView);
    part("their shader on another depth than the scene's", c.dropsOffDepth);
    part("not seen", c.dropsNone);
    part("hidden/shown changes", c.dropSwitches);
    s += " user interface drawn over the picture";
    part("in", c.uiFrames);
    part("not in", c.noUiFrames);
    if (c.frames)
        s += std::format(" full-screen draws into the back buffer {:.2f} a frame ({:.2f} after the interface's first draw: a layer's effects over the picture)",
                         static_cast<double>(c.bbFullscreen) / static_cast<double>(c.frames),
                         static_cast<double>(c.bbFullscreenAfterUi) / static_cast<double>(c.frames));
    while (!s.empty() && s.back() == ',') s.pop_back();
    return s;
}

std::string FrameTracker::RenderReport() {
    const std::string text = FormatCounts(counts_);
    totals_.Add(counts_);
    counts_ = RenderCounts{};
    return text;
}

std::string FrameTracker::SessionRenderReport() const {
    RenderCounts all = totals_;
    all.Add(counts_);
    return FormatCounts(all);
}

} // namespace rr::gfx
