#include "hooks/shader_hooks.h"

#include <d3d11.h>
#include <dxgi1_4.h>
#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

#include "hooks/hook_manager.h"
#include "hooks/remote_probe.h"
#include "utils/log.h"
#include "shaders/blank_drops_ps.h"

using Microsoft::WRL::ComPtr;

namespace rr::hooks {
namespace {

using CreatePixelShaderFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
CreatePixelShaderFn g_createPixelShader = nullptr;

// Every pixel shader made since the hook went in. An object's address is used again once the object is gone: the entry is then
// replaced as the new shader is made (it too comes through the hook).
std::shared_mutex g_mutex;
std::unordered_map<const void*, ShaderIdentity> g_shaders;
// The game's shaders (built in and learnt), their file, the game's name; the devices that made a shader known to be the game's.
sim::GameShaderTable g_table;
std::wstring g_storePath;
std::string g_game;
bool g_storeFailed = false;
void* g_devices[6] = {};
void* g_gameDevices[4] = {};

std::atomic<bool> g_blankGameDrops{false};
std::atomic<std::uint64_t> g_blanked{0};
std::atomic<std::uint64_t> g_made{0}, g_identified{0}, g_madeKnown{0};
std::atomic<std::uint64_t> g_dropDraws{0}, g_dropDrawsByDigest{0}, g_dropDrawsNoIdentity{0};

// The objects of the game's raindrop shaders (IsRaindropObject): written under g_mutex, read without it. A slot is emptied
// when its address comes back from the hook as another shader's - an object that is gone keeps its slot until then. Sixty-four
// are far more than a game makes (one a session in both games, sessions e392 to a400); only the slots in use are compared.
// (Giving the oldest slot up when all are taken was tried and taken out, 2026-11-15: objects made and let go at once - the
// bench's 600 on four threads - pushed out the one object that lives on. What is wanted is to know when an object dies.)
std::atomic<const void*> g_raindropObjects[64];

// (g_mutex held exclusively)
void SetRaindropObject(const void* object, bool is) {
    const int n = g_raindropObjectSlots.load(std::memory_order_relaxed);
    int free = -1;
    for (int i = 0; i < n; ++i) {
        const void* o = g_raindropObjects[i].load(std::memory_order_relaxed);
        if (o == object) {
            if (!is) g_raindropObjects[i].store(nullptr, std::memory_order_relaxed);
            return;
        }
        if (!o && free < 0) free = i;
    }
    if (!is) return;
    if (free < 0 && n < static_cast<int>(std::size(g_raindropObjects))) free = n;
    if (free < 0) return; // (full: the frame's structure still tells those draws)
    g_raindropObjects[free].store(object, std::memory_order_relaxed);
    if (free >= n) g_raindropObjectSlots.store(free + 1, std::memory_order_release);
}

// (g_mutex held exclusively)
bool Remember(void* list[], std::size_t count, void* device) {
    for (std::size_t i = 0; i < count; ++i) {
        if (list[i] == device) return false;
        if (!list[i]) {
            list[i] = device;
            return true;
        }
    }
    return false;
}

void Save() {
    if (g_storePath.empty() || g_storeFailed) return;
    std::ofstream out(g_storePath, std::ios::binary | std::ios::trunc);
    if (out) {
        out << "# RealisticRain: the game's own shaders learnt on this PC, by the digest in their DXBC container (kind, digest, game).\n"
               "# Safe to delete: they are learnt again where the game's raindrop pass is recognised.\n"
            << g_table.Serialize();
    }
    if (!out) {
        g_storeFailed = true;
        LogWarn("The game's shaders learnt on this PC could not be written beside the plugin: they are learnt again next session");
    }
}

HRESULT STDMETHODCALLTYPE CreatePixelShaderDetour(ID3D11Device* device, const void* bytecode, SIZE_T length, ID3D11ClassLinkage* linkage,
                                                  ID3D11PixelShader** shader) {
    InFlight inFlight;
    const HRESULT hr = g_createPixelShader(device, bytecode, length, linkage, shader);
    if (hr != S_OK || !shader || !*shader) return hr;
    g_made.fetch_add(1, std::memory_order_relaxed);
    ShaderIdentity id;
    id.device = device;
    const bool container = sim::DxbcDigest(bytecode, length, id.digest);
    if (container) g_identified.fetch_add(1, std::memory_order_relaxed);
    bool firstOfDevice = false, knownOnNewDevice = false;
    sim::GameShader kind = sim::GameShader::Unknown;
    bool blanked = false;
    if (container && g_blankGameDrops.load(std::memory_order_relaxed)) {
        sim::GameShader k0 = sim::GameShader::Unknown;
        {
            std::shared_lock lock(g_mutex);
            k0 = g_table.Kind(id.digest);
        }
        if (k0 == sim::GameShader::Raindrops) {
            // The game's raindrops: a shader that draws nothing in its place (the game, and any plugin drawing them again, draw nothing).
            ID3D11PixelShader* blank = nullptr;
            if (g_createPixelShader(device, blank_drops_ps, sizeof(blank_drops_ps), nullptr, &blank) == S_OK && blank) {
                (*shader)->Release();
                *shader = blank;
                blanked = true;
                g_blanked.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    {
        std::unique_lock lock(g_mutex);
        g_shaders[*shader] = id; // (without a digest too: an address used again must not keep the shader before's)
        firstOfDevice = Remember(g_devices, std::size(g_devices), device);
        if (container) kind = g_table.Kind(id.digest);
        if (kind != sim::GameShader::Unknown) knownOnNewDevice = Remember(g_gameDevices, std::size(g_gameDevices), device);
        SetRaindropObject(*shader, kind == sim::GameShader::Raindrops); // (also takes a reused address out of the list)
    }
    if (kind != sim::GameShader::Unknown) g_madeKnown.fetch_add(1, std::memory_order_relaxed);
    if (firstOfDevice) LogInfo("Pixel shaders are made on device {} (feature level {:#x})", static_cast<void*>(device), static_cast<unsigned>(device->GetFeatureLevel()));
    if (blanked)
        LogInfo("The game's raindrop shader (DXBC digest {}) made on device {}: swapped for one that draws nothing ([Glass] BlankGameDrops)",
                sim::DigestText(id.digest), static_cast<void*>(device));
    if (knownOnNewDevice)
        LogInfo("A shader known to be the game's ({}, DXBC digest {}) was made on device {}: that is the device the game draws on",
                sim::GameShaderName(kind), sim::DigestText(id.digest), static_cast<void*>(device));
    return hr;
}

} // namespace

std::atomic<int> g_raindropObjectSlots{0};

void SetBlankGameDrops(bool on) {
    if (g_blankGameDrops.exchange(on) != on) LogInfo("The game's raindrop shader: {}", on ? "swapped for one that draws nothing when it is made ([Glass] BlankGameDrops)" : "the game's own");
}

bool IsRaindropObjectSlow(const void* pixelShader) {
    const int n = g_raindropObjectSlots.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (g_raindropObjects[i].load(std::memory_order_relaxed) == pixelShader) return true;
    return false;
}

bool InstallShaderHooks() {
    if (g_createPixelShader) return true;
    // A layer that breaks on a temporary device made in the game (hooks/remote_probe.h): the function found in another process.
    if (!DeviceSensitiveLayer().empty()) {
        const RemoteOffsets* r = RemoteProbeResult();
        void* target = r ? SystemFunctionAt(L"d3d11.dll", r->createPixelShader) : nullptr;
        if (!target) {
            LogWarn("No shader hook (no remote probe result): the game's shaders are not told by their content (the plugin works as before)");
            return false;
        }
        if (!Install(target, reinterpret_cast<void*>(&CreatePixelShaderDetour), reinterpret_cast<void**>(&g_createPixelShader),
                     "ID3D11Device::CreatePixelShader")) {
            g_createPixelShader = nullptr;
            return false;
        }
        LogInfo("Shader hook in the system d3d11.dll (found in another process): every pixel shader made from now on is known by the digest of its DXBC container, and by its device");
        return true;
    }
    // The system's own d3d11.dll, by its full path: a d3d11.dll in the game's folder (ReShade and others install one) is what
    // the process's imports resolve to, and its device would be a wrapper with other functions.
    wchar_t sysDir[MAX_PATH];
    if (!GetSystemDirectoryW(sysDir, MAX_PATH)) return false;
    HMODULE d3d11 = LoadLibraryW((std::wstring(sysDir) + L"\\d3d11.dll").c_str());
    using CreateDeviceFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**,
                                            D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
    auto createDevice = d3d11 ? reinterpret_cast<CreateDeviceFn>(GetProcAddress(d3d11, "D3D11CreateDevice")) : nullptr;
    if (!createDevice) {
        LogWarn("The system's D3D11CreateDevice was not found: the game's shaders are not told by their content (the plugin works as before)");
        return false;
    }
    // A software device: it never touches the GPU driver or the layers attached to it, and its methods are the same functions.
    // Made on the software adapter BY NAME (the system DXGI's EnumWarpAdapter), not with no adapter and the WARP driver type: a
    // layer that takes a device made in the process for the game's own must let this probe go. OptiScaler 0.9.5 (as winmm.dll or
    // dxgi.dll) captures any D3D11 device made with no adapter and lets one on a Microsoft adapter go (its hkD3D11CreateDevice);
    // it captured this probe, which is released a moment later, and the game fell in its next Present - an access violation in
    // the system dxgi.dll (a player's log, 2026-11-16; reproduced here 2026-11-17 with OptiScaler 0.9.5).
    ComPtr<IDXGIAdapter> warp;
    if (HMODULE dxgi = LoadLibraryW((std::wstring(sysDir) + L"\\dxgi.dll").c_str())) {
        using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
        auto createFactory = reinterpret_cast<CreateFactoryFn>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
        ComPtr<IDXGIFactory4> factory;
        if (createFactory && SUCCEEDED(createFactory(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(factory.GetAddressOf()))))
            factory->EnumWarpAdapter(__uuidof(IDXGIAdapter), reinterpret_cast<void**>(warp.GetAddressOf()));
    }
    ComPtr<ID3D11Device> probe;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
    const HRESULT hr = warp ? createDevice(warp.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 1, D3D11_SDK_VERSION, &probe, nullptr, nullptr)
                            : createDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 1, D3D11_SDK_VERSION, &probe, nullptr, nullptr);
    if (!warp) LogWarn("The shader hook's probe device is made with no adapter named (no software adapter found): a layer may take it for the game's");
    if (FAILED(hr) || !probe) {
        LogWarn("No probe device for the shader hook ({:#x}): the game's shaders are not told by their content (the plugin works as before)",
                static_cast<unsigned>(hr));
        return false;
    }
    void* target = (*reinterpret_cast<void***>(probe.Get()))[15]; // ID3D11Device::CreatePixelShader
    char mod[MAX_PATH];
    const char* owner = ModuleNameOf(target, mod, sizeof(mod));
    if (!Install(target, reinterpret_cast<void*>(&CreatePixelShaderDetour), reinterpret_cast<void**>(&g_createPixelShader), "ID3D11Device::CreatePixelShader")) {
        g_createPixelShader = nullptr;
        return false;
    }
    LogInfo("Shader hook in {}: every pixel shader made from now on is known by the digest of its DXBC container, and by its device", owner);
    return true;
}

bool ShaderIdentityOf(const void* pixelShader, ShaderIdentity& out) {
    if (!pixelShader) return false;
    std::shared_lock lock(g_mutex);
    const auto it = g_shaders.find(pixelShader);
    if (it == g_shaders.end() || !it->second.digest) return false;
    out = it->second;
    return true;
}

void SetGameShaderStore(const std::wstring& path, const std::string& game) {
    std::string text;
    {
        std::ifstream in(path, std::ios::binary);
        if (in) text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    int taken = 0, builtIn = 0;
    {
        std::unique_lock lock(g_mutex);
        g_storePath = path;
        g_game = game;
        g_storeFailed = false;
        builtIn = g_table.LearnBuiltIn();
        taken = g_table.Load(text);
    }
    LogInfo("The game's shaders known by their content: {} built in (measured in the games), {} more learnt on this PC before "
            "(RealisticRainShaders.txt), {} in all; this game is '{}'",
            builtIn, taken, g_table.Entries().size(), game);
}

void LearnGameShader(const void* pixelShader, sim::GameShader kind) {
    ShaderIdentity id;
    if (!ShaderIdentityOf(pixelShader, id)) {
        // (made before the hook, or an object the hook did not see made: NoteRaindropDraw counts the draws; said once)
        static std::atomic<bool> said{false};
        if (!said.exchange(true))
            LogInfo("The game's {} shader, shown by the frame's structure, has no identity: it was made before the plugin's shader hook went in, or not "
                    "through the hooked function - it cannot be told by its content in this session",
                    sim::GameShaderName(kind));
        return;
    }
    bool learnt = false, conflict = false;
    {
        std::unique_lock lock(g_mutex);
        learnt = g_table.Learn(id.digest, kind, g_game, false, &conflict);
        if (learnt) {
            Remember(g_gameDevices, std::size(g_gameDevices), id.device);
            Save();
        }
        // Every object of that shader alive now is one of the raindrops' from here on (the one shown, and its like on other devices).
        if (kind == sim::GameShader::Raindrops && g_table.Kind(id.digest) == sim::GameShader::Raindrops)
            for (const auto& [object, known] : g_shaders)
                if (known.digest == id.digest) SetRaindropObject(object, true);
    }
    if (learnt)
        LogInfo("The game's {} shader learnt from the frame's structure: DXBC digest {} (game '{}', made on device {}); kept in "
                "RealisticRainShaders.txt, known from its creation from now on",
                sim::GameShaderName(kind), sim::DigestText(id.digest), g_game, id.device);
    else if (conflict)
        LogWarn("A shader taken for the game's {} by the frame's structure is known as another kind by its digest {}: left as it was",
                sim::GameShaderName(kind), sim::DigestText(id.digest));
}

sim::GameShader GameShaderKind(const void* pixelShader) {
    if (!pixelShader) return sim::GameShader::Unknown;
    std::shared_lock lock(g_mutex);
    const auto it = g_shaders.find(pixelShader);
    return it == g_shaders.end() ? sim::GameShader::Unknown : g_table.Kind(it->second.digest);
}

void NoteRaindropDraw(const void* pixelShader) {
    g_dropDraws.fetch_add(1, std::memory_order_relaxed);
    ShaderIdentity id;
    if (!ShaderIdentityOf(pixelShader, id)) {
        g_dropDrawsNoIdentity.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    bool known = false;
    {
        std::shared_lock lock(g_mutex);
        known = g_table.Kind(id.digest) == sim::GameShader::Raindrops;
    }
    if (known) g_dropDrawsByDigest.fetch_add(1, std::memory_order_relaxed);
}

std::string ShaderReport() {
    if (!g_createPixelShader) return "not hooked";
    const std::uint64_t made = g_made.exchange(0), identified = g_identified.exchange(0), madeKnown = g_madeKnown.exchange(0);
    const std::uint64_t draws = g_dropDraws.exchange(0), byDigest = g_dropDrawsByDigest.exchange(0), noIdentity = g_dropDrawsNoIdentity.exchange(0);
    int devices = 0, gameDevices = 0;
    std::size_t known = 0, objects = 0;
    void* gameDevice = nullptr;
    {
        std::shared_lock lock(g_mutex);
        for (void* d : g_devices) devices += d ? 1 : 0;
        for (void* d : g_gameDevices) gameDevices += d ? 1 : 0;
        gameDevice = g_gameDevices[0];
        known = g_table.Entries().size();
        objects = g_shaders.size();
    }
    return std::format("{} pixel shaders made since the last report ({} DXBC, {} of them known to be the game's), {} objects known, on {} device(s); "
                       "the game's shaders known by content: {} (made on {} device(s), the first {}); raindrop draws the frame's structure recognised: "
                       "{}, {} of them already told by their shader's digest, {} with a shader of no known identity",
                       made, identified, madeKnown, objects, devices, known, gameDevices, gameDevice, draws, byDigest, noIdentity);
}

} // namespace rr::hooks
