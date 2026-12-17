// PresentProbe: a small diagnostic SCS plugin (no telemetry, draws nothing). Named to load FIRST of the plugins, it hooks
// IDXGISwapChain::Present / Present1 of the system DXGI before the others do, so its detour runs LAST: right before the picture
// goes to the screen. It logs (PresentProbe.log beside it):
//  - the call chain of every distinct path a Present comes through (the modules on the stack: who sits above, in order);
//  - the Present functions' first bytes now and then (who hooked them after it, outermost first);
//  - presents per swap chain and per thread every 10 s;
//  - on request (a file PresentProbe.burst beside it), 90 consecutive pictures as they reach the screen (BMP, 1/4 size).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <psapi.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "MinHook.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "user32.lib")

namespace {

std::wstring g_dir;
std::mutex g_logMutex;
FILE* g_log = nullptr;
LARGE_INTEGER g_freq, g_t0;

double Now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart - g_t0.QuadPart) / double(g_freq.QuadPart);
}

void Log(const char* fmt, ...) {
    std::lock_guard lock(g_logMutex);
    if (!g_log) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(g_log, "%02d:%02d:%02d.%03d [%5lu] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentThreadId());
    va_list a;
    va_start(a, fmt);
    vfprintf(g_log, fmt, a);
    va_end(a);
    fputc('\n', g_log);
    fflush(g_log);
}

std::string ModuleOf(const void* addr) {
    HMODULE m = nullptr;
    if (!addr || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     static_cast<LPCWSTR>(addr), &m))
        return "?";
    char path[MAX_PATH] = {};
    GetModuleFileNameA(m, path, MAX_PATH);
    const char* s = strrchr(path, '\\');
    char buf[MAX_PATH + 32];
    snprintf(buf, sizeof(buf), "%s+0x%llx", s ? s + 1 : path, (unsigned long long)((const char*)addr - (const char*)m));
    return buf;
}
std::string ModuleNameOf(const void* addr) {
    std::string s = ModuleOf(addr);
    const size_t p = s.find('+');
    return p == std::string::npos ? s : s.substr(0, p);
}

// Where a function's first instruction jumps, if it is a jump (a hook's patch); nullptr otherwise.
const void* JumpTarget(const void* fn) {
    const uint8_t* p = static_cast<const uint8_t*>(fn);
    __try {
        if (p[0] == 0xE9) return p + 5 + *reinterpret_cast<const int32_t*>(p + 1);
        if (p[0] == 0xFF && p[1] == 0x25) return *reinterpret_cast<void* const*>(p + 6 + *reinterpret_cast<const int32_t*>(p + 2));
        if (p[0] == 0x48 && p[1] == 0xB8 && p[10] == 0xFF && p[11] == 0xE0) return *reinterpret_cast<void* const*>(p + 2); // mov rax; jmp rax
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return nullptr;
}

int ReadBytes(const void* fn, uint8_t* out, int n) {
    __try {
        for (int i = 0; i < n; ++i) out[i] = static_cast<const uint8_t*>(fn)[i];
        return n;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

std::string Bytes(const void* fn, int n) {
    uint8_t b[32] = {};
    const int got = ReadBytes(fn, b, n > 32 ? 32 : n);
    std::string s;
    for (int i = 0; i < got; ++i) {
        char t[4];
        snprintf(t, sizeof(t), "%02X ", b[i]);
        s += t;
    }
    return s;
}

// The jumps from a function's start, followed (the hooks laid over it, the last one first).
std::string JumpChain(const void* fn) {
    std::string s;
    const void* p = fn;
    for (int i = 0; i < 6; ++i) {
        const void* t = JumpTarget(p);
        if (!t) break;
        // (a relay inside the same module: follow on; a jump into another module: a hook's detour)
        s += " -> " + ModuleOf(t);
        p = t;
    }
    return s.empty() ? " (no jump: not hooked at its start)" : s;
}

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
PresentFn g_present = nullptr;
Present1Fn g_present1 = nullptr;
void* g_presentAddr = nullptr;
void* g_present1Addr = nullptr;

std::mutex g_statMutex;
std::map<std::string, uint64_t> g_chains;          // the call chain -> presents
std::map<std::pair<void*, DWORD>, uint64_t> g_per; // (swap chain, thread) -> presents in the period
std::atomic<uint64_t> g_frame{0};
std::atomic<bool> g_sync{false}; // CTRL+SHIFT+F11: wait for the GPU before each present
ID3D11Query* g_query = nullptr;
ID3D11Device* g_queryDev = nullptr;

// ---- burst
std::atomic<int> g_burstLeft{0};
int g_burstIndex = 0;
double g_burstT0 = 0;
ID3D11Texture2D* g_staging = nullptr;
UINT g_stW = 0, g_stH = 0;
DXGI_FORMAT g_stF = DXGI_FORMAT_UNKNOWN;
FILE* g_burstTimes = nullptr;

void WriteBmp(const std::wstring& path, const std::vector<uint8_t>& bgr, int w, int h) {
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return;
    const int row = (w * 3 + 3) & ~3;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + row * h;
    ih.biSize = sizeof(ih);
    ih.biWidth = w;
    ih.biHeight = h; // bottom-up
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    std::vector<uint8_t> line(row, 0);
    for (int y = h - 1; y >= 0; --y) {
        memcpy(line.data(), &bgr[size_t(y) * w * 3], size_t(w) * 3);
        fwrite(line.data(), 1, row, f);
    }
    fclose(f);
}

void Capture(IDXGISwapChain* sc) {
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb))) || !bb) return;
    D3D11_TEXTURE2D_DESC d{};
    bb->GetDesc(&d);
    const bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    const bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS;
    if ((!bgra && !rgba) || d.SampleDesc.Count != 1) {
        Log("burst: back buffer format %d / %u samples not captured", d.Format, d.SampleDesc.Count);
        g_burstLeft = 0;
        bb->Release();
        return;
    }
    ID3D11Device* dev = nullptr;
    bb->GetDevice(&dev);
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (!g_staging || g_stW != d.Width || g_stH != d.Height || g_stF != d.Format) {
        if (g_staging) g_staging->Release(), g_staging = nullptr;
        D3D11_TEXTURE2D_DESC s = d;
        s.Usage = D3D11_USAGE_STAGING;
        s.BindFlags = 0;
        s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        s.MiscFlags = 0;
        s.MipLevels = 1;
        s.ArraySize = 1;
        if (FAILED(dev->CreateTexture2D(&s, nullptr, &g_staging))) g_staging = nullptr;
        g_stW = d.Width, g_stH = d.Height, g_stF = d.Format;
    }
    if (g_staging) {
        ctx->CopyResource(g_staging, bb);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx->Map(g_staging, 0, D3D11_MAP_READ, 0, &m))) {
            const int w = int(d.Width / 4), h = int(d.Height / 4);
            std::vector<uint8_t> out(size_t(w) * h * 3);
            for (int y = 0; y < h; ++y) {
                const uint8_t* src = static_cast<const uint8_t*>(m.pData) + size_t(y * 4 + 2) * m.RowPitch;
                for (int x = 0; x < w; ++x) {
                    const uint8_t* p = src + size_t(x * 4 + 2) * 4;
                    uint8_t* o = &out[(size_t(y) * w + x) * 3];
                    if (bgra) o[0] = p[0], o[1] = p[1], o[2] = p[2];
                    else o[0] = p[2], o[1] = p[1], o[2] = p[0];
                }
            }
            ctx->Unmap(g_staging, 0);
            wchar_t name[64];
            swprintf(name, 64, L"PresentProbe_%03d.bmp", g_burstIndex);
            WriteBmp(g_dir + L"PresentProbeCaptures\\" + name, out, w, h);
            if (g_burstTimes) fprintf(g_burstTimes, "%d %.4f frame %llu\n", g_burstIndex, Now() - g_burstT0, (unsigned long long)g_frame.load()), fflush(g_burstTimes);
            ++g_burstIndex;
        }
    }
    ctx->Release();
    dev->Release();
    bb->Release();
    if (--g_burstLeft == 0) {
        if (g_burstTimes) fclose(g_burstTimes), g_burstTimes = nullptr;
        Log("burst: %d pictures written to PresentProbeCaptures", g_burstIndex);
    }
}

void SyncGpu(IDXGISwapChain* sc) {
    ID3D11Device* dev = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || !dev) return;
    if (g_queryDev != dev) {
        if (g_query) g_query->Release(), g_query = nullptr;
        D3D11_QUERY_DESC q{D3D11_QUERY_EVENT, 0};
        dev->CreateQuery(&q, &g_query);
        g_queryDev = dev;
    }
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (g_query && ctx) {
        ctx->End(g_query);
        ctx->Flush();
        BOOL done = FALSE;
        const double t0 = Now();
        while (ctx->GetData(g_query, &done, sizeof(done), 0) != S_OK && Now() - t0 < 0.1) YieldProcessor();
    }
    if (ctx) ctx->Release();
    dev->Release();
}

void Note(void* sc) {
    void* frames[40];
    const USHORT n = RtlCaptureStackBackTrace(1, 40, frames, nullptr);
    std::string chain, last;
    for (USHORT i = 0; i < n; ++i) {
        const std::string m = ModuleNameOf(frames[i]);
        if (m != last) {
            if (!chain.empty()) chain += " < ";
            chain += m;
            last = m;
        }
    }
    const uint64_t f = ++g_frame;
    bool fresh = false;
    {
        std::lock_guard lock(g_statMutex);
        fresh = g_chains[chain]++ == 0;
        ++g_per[{sc, GetCurrentThreadId()}];
    }
    if (fresh) {
        // (the full addresses once per chain: which function of each module)
        std::string full;
        for (USHORT i = 0; i < n && i < 24; ++i) full += (i ? " < " : "") + ModuleOf(frames[i]);
        Log("NEW present path (frame %llu, swap chain %p): %s", (unsigned long long)f, sc, chain.c_str());
        Log("    addresses: %s", full.c_str());
    }
}

HRESULT STDMETHODCALLTYPE PresentDetour(IDXGISwapChain* sc, UINT sync, UINT flags) {
    Note(sc);
    if (g_burstLeft > 0 && !(flags & DXGI_PRESENT_TEST)) Capture(sc);
    else if (g_sync && !(flags & DXGI_PRESENT_TEST)) SyncGpu(sc);
    return g_present(sc, sync, flags);
}
HRESULT STDMETHODCALLTYPE Present1Detour(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
    Note(sc);
    if (g_burstLeft > 0 && !(flags & DXGI_PRESENT_TEST)) Capture(sc);
    else if (g_sync && !(flags & DXGI_PRESENT_TEST)) SyncGpu(sc);
    return g_present1(sc, sync, flags, p);
}

LRESULT CALLBACK DummyProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

bool FindPresent() {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = DummyProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PresentProbeDummy";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    HMODULE realDxgi = LoadLibraryW((std::wstring(sys) + L"\\dxgi.dll").c_str());
    using CF1 = HRESULT(WINAPI*)(REFIID, void**);
    auto cf = realDxgi ? reinterpret_cast<CF1>(GetProcAddress(realDxgi, "CreateDXGIFactory1")) : nullptr;
    IDXGIFactory1* factory = nullptr;
    IDXGISwapChain* sc = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    const D3D_FEATURE_LEVEL lv[] = {D3D_FEATURE_LEVEL_11_0};
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferCount = 1;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferDesc.Width = 64;
    desc.BufferDesc.Height = 64;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.OutputWindow = hwnd;
    desc.SampleDesc.Count = 1;
    desc.Windowed = TRUE;
    if (cf && SUCCEEDED(cf(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
        IDXGIAdapter* ad = nullptr;
        IDXGIFactory4* f4 = nullptr;
        if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&f4)))) {
            f4->EnumWarpAdapter(__uuidof(IDXGIAdapter), reinterpret_cast<void**>(&ad));
            f4->Release();
        }
        if (ad && SUCCEEDED(D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, lv, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
            factory->CreateSwapChain(dev, &desc, &sc);
        if (ad) ad->Release();
    }
    bool ok = false;
    if (sc) {
        g_presentAddr = (*reinterpret_cast<void***>(sc))[8];
        IDXGISwapChain1* sc1 = nullptr;
        if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&sc1)))) {
            g_present1Addr = (*reinterpret_cast<void***>(sc1))[22];
            sc1->Release();
        }
        ok = true;
        sc->Release();
    }
    if (ctx) ctx->Release();
    if (dev) dev->Release();
    if (factory) factory->Release();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return ok;
}

void Watch() {
    double lastReport = 0;
    int checks = 0;
    for (;;) {
        Sleep(200);
        const double t = Now();
        // the burst request
        {
            // ALT+1..4: the Realistic Rain harness's wiper overrides (A/B of which blade reading the water is wiped with)
            static bool wasAlt[4] = {};
            static const char* cmds[4] = {"override bladepicture 0", "override bladelag 1", "override bladelag 0", "override clear"};
            static const int tones[4] = {700, 900, 1100, 400};
            const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
            for (int k = 0; k < 4; ++k) {
                const bool down = alt && (GetAsyncKeyState('1' + k) & 0x8000);
                if (down && !wasAlt[k]) {
                    FILE* c = _wfopen((g_dir + L"RealisticRainPlugin.commands").c_str(), L"a");
                    if (c) fprintf(c, "%s\n", cmds[k]), fclose(c);
                    Log("ALT+%d: Realistic Rain '%s'", k + 1, cmds[k]);
                    Beep(tones[k], 150);
                }
                wasAlt[k] = down;
            }
        }
        if (false) {
            static bool was = false;
            const bool f11 = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000) && (GetAsyncKeyState(VK_F11) & 0x8000);
            if (f11 && !was) {
                g_sync = !g_sync;
                Log("CTRL+SHIFT+F11: wait for the GPU before each present %s", g_sync ? "ON" : "OFF");
                Beep(g_sync ? 1200 : 500, 150);
            }
            was = f11;
        }
        const std::wstring req = g_dir + L"PresentProbe.burst";
        // CTRL+SHIFT+F10 in the game: the probe's burst and the Realistic Rain harness's at once (its burst of the same frames)
        const bool hot = false; // (the burst by hotkey froze the game for half a minute: by the request file only)
        if (g_burstLeft == 0 && (hot || GetFileAttributesW(req.c_str()) != INVALID_FILE_ATTRIBUTES)) {
            DeleteFileW(req.c_str());
            if (hot) {
                FILE* c = _wfopen((g_dir + L"RealisticRainPlugin.commands").c_str(), L"w");
                if (c) fputs("burst flick 60 1\n", c), fclose(c);
                Log("CTRL+SHIFT+F10: Realistic Rain burst requested too");
                Beep(880, 120);
            }
            CreateDirectoryW((g_dir + L"PresentProbeCaptures").c_str(), nullptr);
            g_burstTimes = _wfopen((g_dir + L"PresentProbeCaptures\\PresentProbe_times.txt").c_str(), L"w");
            g_burstIndex = 0;
            g_burstT0 = Now();
            Log("burst: 60 pictures from the next present on (frame %llu)", (unsigned long long)g_frame.load());
            g_burstLeft = 60;
        }
        // who hooked the Present functions over this probe (at 3, 15, 60 s and every 2 min)
        const double marks[] = {3, 15, 60};
        if ((checks < 3 && t >= marks[checks]) || (checks >= 3 && t >= 60 + 120.0 * (checks - 2))) {
            ++checks;
            Log("Present  at %s: first bytes %s| jumps%s", ModuleOf(g_presentAddr).c_str(), Bytes(g_presentAddr, 14).c_str(), JumpChain(g_presentAddr).c_str());
            if (g_present1Addr)
                Log("Present1 at %s: first bytes %s| jumps%s", ModuleOf(g_present1Addr).c_str(), Bytes(g_present1Addr, 14).c_str(), JumpChain(g_present1Addr).c_str());
        }
        if (t - lastReport >= 10.0) {
            lastReport = t;
            std::lock_guard lock(g_statMutex);
            std::string s;
            for (auto& [k, v] : g_per) {
                char b[96];
                snprintf(b, sizeof(b), " [swap chain %p thread %lu: %llu]", k.first, k.second, (unsigned long long)v);
                s += b;
            }
            g_per.clear();
            Log("presents in the last 10 s:%s", s.empty() ? " none" : s.c_str());
            if (lastReport > 0 && int(t) % 60 < 10) {
                for (auto& [k, v] : g_chains) Log("  path x%llu: %s", (unsigned long long)v, k.c_str());
            }
        }
    }
}

bool g_started = false;

void Start() {
    if (g_started) return;
    g_started = true;
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_t0);
    wchar_t path[MAX_PATH];
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&Start), &self);
    GetModuleFileNameW(self, path, MAX_PATH);
    g_dir = path;
    g_dir = g_dir.substr(0, g_dir.find_last_of(L'\\') + 1);
    g_log = _wfopen((g_dir + L"PresentProbe.log").c_str(), L"w");
    Log("PresentProbe 1 (diagnostic: who handles the picture between the plugins and the screen)");
    // the modules loaded now (the plugins before and after this one)
    HMODULE mods[512];
    DWORD need = 0;
    if (EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) {
        std::string s;
        for (DWORD i = 0; i < need / sizeof(HMODULE); ++i) {
            char p[MAX_PATH];
            GetModuleFileNameA(mods[i], p, MAX_PATH);
            if (strstr(p, "steamapps") || strstr(p, "Steam\\") || strstr(p, "Medal") || strstr(p, "RTSS") || strstr(p, "overlay"))
                s += std::string(" ") + (strrchr(p, '\\') ? strrchr(p, '\\') + 1 : p);
        }
        Log("modules at start:%s", s.c_str());
    }
    if (!FindPresent()) {
        Log("no dummy swap chain: nothing hooked");
        return;
    }
    Log("Present  at %s, before hooking: first bytes %s| jumps%s", ModuleOf(g_presentAddr).c_str(), Bytes(g_presentAddr, 14).c_str(), JumpChain(g_presentAddr).c_str());
    if (g_present1Addr)
        Log("Present1 at %s, before hooking: first bytes %s| jumps%s", ModuleOf(g_present1Addr).c_str(), Bytes(g_present1Addr, 14).c_str(), JumpChain(g_present1Addr).c_str());
    MH_Initialize();
    MH_STATUS a = MH_CreateHook(g_presentAddr, reinterpret_cast<void*>(&PresentDetour), reinterpret_cast<void**>(&g_present));
    if (a == MH_OK) a = MH_EnableHook(g_presentAddr);
    MH_STATUS b = MH_UNKNOWN;
    if (g_present1Addr && g_present1Addr != g_presentAddr) {
        b = MH_CreateHook(g_present1Addr, reinterpret_cast<void*>(&Present1Detour), reinterpret_cast<void**>(&g_present1));
        if (b == MH_OK) b = MH_EnableHook(g_present1Addr);
    }
    Log("hooked: Present %s, Present1 %s", MH_StatusToString(a), MH_StatusToString(b));
    std::thread(Watch).detach();
}

} // namespace

extern "C" __declspec(dllexport) long scs_telemetry_init(const unsigned int, const void* const) {
    Start();
    return 0; // SCS_RESULT_ok
}
extern "C" __declspec(dllexport) void scs_telemetry_shutdown() {
    Log("shutdown after %llu presents", (unsigned long long)g_frame.load());
}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) { return TRUE; }
