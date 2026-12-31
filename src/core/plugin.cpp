#include "core/plugin.h"

#include <shlobj.h>
#include <intrin.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <format>
#include <fstream>
#include <iterator>

#include "audio/air_sound.h"
#include "core/dev_extension.h"
#include "core/diagnostics.h"
#include "core/version.h"
#include "game/steer_setting.h"
#include "game/game_info.h"
#include "graphics/rain_system.h"
#include "graphics/vr_eyes.h"
#include "hooks/d3d11_hooks.h"
#include "hooks/dxgi_hooks.h"
#include "hooks/hook_manager.h"
#include "hooks/input_hooks.h"
#include "hooks/shader_hooks.h"
#include "scssdk_telemetry.h"
#include "simulation/upload_reader.h"
#include "ui/panel.h"
#include "ui/panel_fields.h"
#include "utils/log.h"
#include "utils/seh.h"
#include "utils/zip_writer.h"

namespace rr {
namespace {

constexpr double kFogHintSeconds = 10.0; // how long the fog's hint shows (Plugin::FogHintAlpha)
constexpr double kFogHintFade = 0.5;     // s: it fades in and out
// (the water that stays away: its times are sim::WaterFaultMonitor's, simulation/water_fault.h)

void SdkLogSink(LogLevel level, const char* message);
scs_log_t g_sdkLog = nullptr;
DWORD g_sdkThread = 0; // the game's main thread: the SDK takes calls from it only

void SdkLogSink(LogLevel level, const char* message) {
    // The SDK is not thread safe and calls into it must come from the main thread (external/scs_sdk/readme.txt). Warnings from
    // the signature scan, the render thread or the window procedure stay in the plugin's own log.
    if (!g_sdkLog || GetCurrentThreadId() != g_sdkThread) return;
    g_sdkLog(level == LogLevel::Error ? SCS_LOG_TYPE_error : SCS_LOG_TYPE_warning, message);
}

// The game's message loop turns ALT+key into WM_SYSCHAR ('r' for ALT+R) before any window procedure sees it: left to
// DefWindowProc it is a menu mnemonic with no menu, and Windows beeps. True when `ch` is that character for the hotkey.
// The frame tracker's views of the picture (FrameTracker::ViewLayout) to the rain system.
void SendViewLayout(RainSystem& rain, const gfx::FrameTracker::ViewLayout& views) {
    RainSystem::ViewPlacement places[RainSystem::kMaxViews];
    const int count = views.Multi() ? static_cast<int>(std::min<UINT>(views.count, RainSystem::kMaxViews)) : 0;
    for (int v = 0; v < count; ++v) {
        const gfx::FrameTracker::ViewPlace& vp = views.views[static_cast<size_t>(v)];
        places[v] = RainSystem::ViewPlacement{vp.rect.left, vp.rect.top, vp.rect.right, vp.rect.bottom, vp.width, vp.height, vp.placed};
    }
    rain.SetViewLayout(count, views.Multi() ? views.main : -1, places);
}

bool IsAltCharOf(const Hotkey& hk, WPARAM ch) {
    if (!hk.alt) return false;
    const unsigned vk = hk.vk;
    const auto c = static_cast<unsigned>(ch);
    const bool letter = vk >= 'A' && vk <= 'Z' && (c == vk || c == vk + ('a' - 'A'));
    const bool digit = vk >= '0' && vk <= '9' && c == vk;
    return letter || digit;
}

std::filesystem::path ModuleDirectory(HMODULE module) {
    wchar_t buf[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(module, buf, static_cast<DWORD>(std::size(buf)));
    return std::filesystem::path(std::wstring(buf, n)).parent_path();
}

bool DirectoryWritable(const std::filesystem::path& dir) {
    const auto probe = dir / L"RealisticRainPlugin.write_test";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

std::filesystem::path DocumentsGameDir() {
    PWSTR docs = nullptr;
    std::filesystem::path p;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) p = std::filesystem::path(docs) / game::CurrentInfo().documentsFolder;
    CoTaskMemFree(docs);
    return p;
}

std::string FileVersionOf(const wchar_t* path) {
    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeW(path, &handle);
    if (!size) return "?";
    std::vector<std::uint8_t> data(size);
    if (!GetFileVersionInfoW(path, 0, size, data.data())) return "?";
    VS_FIXEDFILEINFO* info = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) || !info) return "?";
    return std::format("{}.{}.{}.{}", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS),
                       LOWORD(info->dwFileVersionLS));
}

// A string of a file's version resource ("ProductName", "FileDescription"), empty when it has none.
std::string VersionString(const std::vector<std::uint8_t>& data, const wchar_t* key) {
    struct Translation {
        WORD language, codePage;
    }* tr = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&tr), &len) || !tr || len < sizeof(Translation)) return {};
    wchar_t path[96];
    swprintf_s(path, L"\\StringFileInfo\\%04x%04x\\%s", tr->language, tr->codePage, key);
    wchar_t* value = nullptr;
    if (!VerQueryValueW(data.data(), path, reinterpret_cast<void**>(&value), &len) || !value || !len) return {};
    char utf8[160] = {};
    WideCharToMultiByte(CP_UTF8, 0, value, -1, utf8, sizeof(utf8) - 1, nullptr, nullptr);
    return utf8;
}

// Every module loaded from the game's own folder (graphics proxies, loaders, the SDK plugins beside this one), with its size
// and what its version resource says it is: a log that names "dxgi.dll" does not say whose dxgi.dll (a player's of
// 2026-11-10 had ReShade, a graphics mod's files and three other plugins that hook Direct3D or DirectInput; which one
// mattered could not be told). Modules already listed are left out, so a second call lists what was loaded since.
void LogGameFolderModules(const char* when) {
    static std::vector<HMODULE> listed;
    wchar_t exe[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    std::wstring folder = std::filesystem::path(exe).parent_path().wstring();
    for (auto& ch : folder) ch = static_cast<wchar_t>(towlower(ch));
    std::vector<HMODULE> mods(1024);
    DWORD needed = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed)) return;
    mods.resize(std::min<std::size_t>(mods.size(), needed / sizeof(HMODULE)));
    int count = 0;
    for (HMODULE h : mods) {
        if (std::find(listed.begin(), listed.end(), h) != listed.end()) continue;
        wchar_t path[MAX_PATH * 2];
        if (!GetModuleFileNameW(h, path, static_cast<DWORD>(std::size(path)))) continue;
        std::wstring lower = path;
        for (auto& ch : lower) ch = static_cast<wchar_t>(towlower(ch));
        const bool reshade = GetProcAddress(h, "ReShadeRegisterAddon") != nullptr; // ReShade under any file name, wherever it lies
        if (lower.rfind(folder, 0) != 0 && !reshade) continue;
        if (_wcsicmp(path, exe) == 0) continue;
        listed.push_back(h);
        std::error_code ec;
        const auto size = std::filesystem::file_size(path, ec);
        std::string product, description;
        DWORD handle = 0;
        if (const DWORD vsize = GetFileVersionInfoSizeW(path, &handle)) {
            std::vector<std::uint8_t> data(vsize);
            if (GetFileVersionInfoW(path, 0, vsize, data.data())) {
                product = VersionString(data, L"ProductName");
                description = VersionString(data, L"FileDescription");
            }
        }
        const std::string relative = std::filesystem::path(lower.rfind(folder, 0) == 0 ? std::wstring(path).substr(folder.size() + 1) : std::wstring(path)).string();
        LogInfo("Module ({}): {} ({} bytes, version {}{}{}){}", when, relative, ec ? 0ull : static_cast<unsigned long long>(size), FileVersionOf(path),
                product.empty() ? "" : ", product '" + product + "'", description.empty() ? "" : ", '" + description + "'",
                reshade ? " - this is ReShade (it exports ReShadeRegisterAddon)" : "");
        ++count;
    }
    if (count == 0 && listed.empty()) LogInfo("Module ({}): none loaded from the game's folder but the game", when);
}

void LogEnvironment() {
    wchar_t exe[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    LogInfo("Game executable: {} (file version {})", std::filesystem::path(exe).string(), FileVersionOf(exe));
    // Modules that matter for compatibility (graphics proxies/overlays).
    const wchar_t* interesting[] = {L"dxgi.dll", L"d3d11.dll", L"dinput8.dll", L"RTSSHooks64.dll", L"gameoverlayrenderer64.dll",
                                    L"nvngx_dlss.dll", L"core_ets2mp.dll", L"core_atsmp.dll", L"ReShade64.dll"};
    for (const wchar_t* m : interesting) {
        HMODULE h = GetModuleHandleW(m);
        if (!h) continue;
        wchar_t path[MAX_PATH * 2];
        GetModuleFileNameW(h, path, static_cast<DWORD>(std::size(path)));
        LogInfo("Loaded module: {}", std::filesystem::path(path).string());
    }
    const auto gameDxgi = std::filesystem::path(exe).parent_path() / L"dxgi.dll";
    if (std::filesystem::exists(gameDxgi))
        LogInfo("A dxgi.dll proxy is present in the game folder (snowymoon or similar); hooks target the system DXGI code");
    LogGameFolderModules("at start");
}

LogLevel ParsedLevel(const std::string& text) {
    LogLevel l = LogLevel::Info;
    ParseLogLevel(text, l);
    return l;
}

// "a, b, c" of at most `max` items ("... and N more").
std::string JoinList(const std::vector<std::string>& items, std::size_t max = 40) {
    std::string s;
    for (std::size_t i = 0; i < items.size() && i < max; ++i) s += (i ? ", " : "") + items[i];
    if (items.size() > max) s += std::format(" ... and {} more", items.size() - max);
    return s;
}

} // namespace

namespace {
// BINO QAP's build: the rain is always the game's own, the water always the newest look - whatever an older cfg says.
void UseGameRainAndNewWater(Config& c) {
    c.rainSource = RainSource::Game;
    c.waterLook = WaterLook::Reference;
}
} // namespace

Plugin& Plugin::Instance() {
    // Never destroyed: when the game exits without scs_telemetry_shutdown, destroying it would meet threads still running
    // (std::terminate) and hooks still pointing into it.
    static Plugin& plugin = *new Plugin;
    return plugin;
}

bool Plugin::Init(std::uint32_t apiVersion, const scs_telemetry_init_params_v100_t* params) {
    // ---- the game this is (SDK id, the executable's name as the fallback): its Documents folder, name and multiplayer module
    {
        wchar_t exePath[MAX_PATH * 2];
        const DWORD exeLen = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
        const std::string exe = std::filesystem::path(std::wstring(exePath, exeLen)).filename().string();
        game::SetCurrent(game::DetectGame(params->common.game_id ? params->common.game_id : "", exe));
    }
    // ---- files next to the DLL (fallback: Documents\<the game's folder>)
    dir_ = ModuleDirectory(module_);
    if (!DirectoryWritable(dir_)) {
        const auto docs = DocumentsGameDir();
        if (!docs.empty()) dir_ = docs;
    }
    cfgPath_ = dir_ / L"RealisticRainPlugin.cfg";
    logPath_ = dir_ / L"RealisticRainPlugin.log";
    Log::Init(logPath_, LogLevel::Info);
    g_sdkLog = params->common.log;
    g_sdkThread = GetCurrentThreadId();
    Log::SetSink(&SdkLogSink);
    LogInfo("RealisticRain plugin {} (built {} {}) starting", RR_VERSION_STRING, __DATE__, __TIME__);
    {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        sessionStartQpc_ = static_cast<std::uint64_t>(now.QuadPart);
    }
    buildLine_ = diag::BuildIdentity(module_);
    sessionStartFile_ = std::filesystem::file_time_type::clock::now();
    LogInfo("Build: {}", buildLine_);
    LogEnvironment();
    {
        // VR: ETS2/ATS 1.62 run in a headset only with -experimental_vr and a runtime's option (-openvr, -openxr, -oculus); without
        // the first the game says so and stays on the screen (the design notes, session s177a).
        std::wstring cmd = GetCommandLineW();
        for (auto& ch : cmd) ch = static_cast<wchar_t>(towlower(ch));
        auto has = [&cmd](const wchar_t* option) {
            const std::wstring o(option);
            for (std::size_t at = cmd.find(o); at != std::wstring::npos; at = cmd.find(o, at + 1)) {
                const std::size_t end = at + o.size();
                if ((at == 0 || iswspace(cmd[at - 1]) || cmd[at - 1] == L'"') && (end == cmd.size() || iswspace(cmd[end]) || cmd[end] == L'"')) return true;
            }
            return false;
        };
        const bool experimental = has(L"-experimental_vr");
        const char* runtime = has(L"-openvr") ? "OpenVR (SteamVR)" : has(L"-openxr") ? "OpenXR" : has(L"-oculus") ? "Oculus" : nullptr;
        vrMode_ = experimental && runtime;
        if (vrMode_)
            LogInfo("VR: the game was started in a headset ({}, -experimental_vr): the water goes into each eye's picture", runtime);
        else if (runtime)
            LogWarn("VR: {} asked for without -experimental_vr: ETS2/ATS 1.62 then stay on the screen (the game's log says so); add -experimental_vr "
                    "to play in the headset",
                    runtime);
    }
    {
        // A dxgi.dll of the game's own folder loaded (snowymoon or another proxy): for the self-check.
        wchar_t exe[MAX_PATH * 2], dxgi[MAX_PATH * 2];
        GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
        const HMODULE h = GetModuleHandleW(L"dxgi.dll");
        dxgiProxy_ = h && GetModuleFileNameW(h, dxgi, static_cast<DWORD>(std::size(dxgi))) &&
                     _wcsicmp(std::filesystem::path(dxgi).parent_path().c_str(), std::filesystem::path(exe).parent_path().c_str()) == 0;
    }
    diag::LogGameRenderSettings(DocumentsGameDir());
    reshadeLogged_ = diag::LogReShade();
    {
        const game::GameInfo& g = game::CurrentInfo();
        LogInfo("Game: {} (SDK id '{}', Steam app {}, multiplayer module {})", g.displayName, g.sdkId, g.steamAppId, g.multiplayerModule);
    }

    // ---- configuration (generated on first run)
    const ConfigLoadResult loaded = LoadConfig(cfgPath_, config_);
    UseGameRainAndNewWater(config_);
    // BINO QAP: a configuration from before the guide still has the original mod's keys (ALT+R): ours from now on
    if (!config_.welcomeSeen) {
        if (config_.menuHotkey == Hotkey{'R', false, false, true}) config_.menuHotkey = Config{}.menuHotkey;
        if (config_.menuHotkey2 == Hotkey{'R', true, true, false}) config_.menuHotkey2 = Config{}.menuHotkey2;
    }
    std::error_code existsEc;
    if (!loaded.fileExisted && std::filesystem::exists(cfgPath_, existsEc)) {
        // There, but it cannot be read (held by another program, no permission): the player's file is not written over.
        LogError("Could not read {}: the default settings are used and the file is left as it is", cfgPath_.string());
    } else if (!loaded.fileExisted) {
        std::string err;
        if (rr::SaveConfig(cfgPath_, config_, &err)) LogInfo("Created default configuration {}", cfgPath_.string());
        else LogError("Could not create {}: {}", cfgPath_.string(), err);
    } else {
        for (const auto& w : loaded.warnings) LogWarn("Config: {}", w);
        LogInfo("Loaded configuration {}", cfgPath_.string());
    }
    std::error_code ec;
    cfgWriteTime_ = std::filesystem::last_write_time(cfgPath_, ec);
    // The rain schedule's own file beside the settings (an older plugin that saves the settings would drop a section it does not
    // know; it never touches this file): no file, no schedule.
    schedulePath_ = cfgPath_.parent_path() / L"RealisticRainSchedule.cfg";
    LoadSchedule(true);
    // Forced weather changes only: in sessions e440-e442 (ETS2 1.62) the game took no `g_set_weather 1 i` within 25 to 122 s and
    // the night sky did not change in 2 minutes - the sky now closes at once when the clouds begin, with no rain yet.
    weatherDirector_.SetInterpolated(false);
    {
        // What the player changed (the panel writes the file): the defaults are the plugin's own and need no line.
        const auto changed = ConfigDifferences(Config{}, config_);
        LogInfo("Settings: {} differ from the defaults{}{}", changed.size(), changed.empty() ? "" : ": ", JoinList(changed));
        loggedConfig_ = config_;
    }
    Log::SetLevel(ParsedLevel(config_.logLevel));
    acOn_ = config_.acStartsOn;
    airSound_ = std::make_unique<AirSound>(); // opens no audio device until the blower runs

    // ---- SDK telemetry
    if (!telemetry_.Init(apiVersion, params)) {
        LogError("Telemetry registration failed; plugin disabled");
        return false;
    }
    telemetry_.SetFrameEndCallback([this](const game::TelemetrySnapshot& s) { OnGameFrameEnd(s); });

    // ---- graphics and input hooks (all failures are non-fatal: the plugin degrades, the game keeps running)
    QueryPerformanceFrequency(&qpcFreq_);
    // Pinned before the first hook: if anything below fails, the game may unload the DLL while hooks already point into it, and
    // other overlays (snowymoon, RTSS, Steam) may chain onto ours.
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&Plugin::Instance), &pinned);
    if (hooks::Initialize()) {
        hooks::DxgiCallbacks cb;
        cb.beforePresent = [](IDXGISwapChain* sc, UINT sync, UINT flags) { Plugin::Instance().OnPresent(sc, sync, flags); };
        cb.beforeResize = [](IDXGISwapChain* sc) { Plugin::Instance().OnBeforeResize(sc); };
        cb.afterResize = [](IDXGISwapChain* sc, HRESULT hr) { Plugin::Instance().OnAfterResize(sc, hr); };
        cb.afterPresent = [](IDXGISwapChain* sc, HRESULT) { Plugin::Instance().AfterPresent(sc); };
        if (!hooks::InstallDxgiHooks(cb)) LogError("DXGI hooks unavailable: overlay and rain rendering disabled");
        {
            // The game's shaders told by their content (hooks/shader_hooks.h). What was learnt on this PC is read before the hook
            // goes in: a shader known from an earlier session is then told as it is made.
            wchar_t exePath[MAX_PATH * 2];
            const DWORD exeLen = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
            const std::filesystem::path exe(std::wstring(exePath, exeLen));
            hooks::SetGameShaderStore((dir_ / L"RealisticRainShaders.txt").wstring(), exe.stem().string() + " " + FileVersionOf(exe.c_str()));
            hooks::SetBlankGameDrops(config_.blankGameDrops);
            hooks::InstallShaderHooks();
        }
        hooks::InstallDirectInputHooks();
    }

    // ---- game memory signatures (background: scanning 30 MB of code takes a moment)
    steerThread_ = std::thread([this] {
        game::SteerSetting was;
        bool first = true;
        while (active_.load()) {
            game::SteerSetting now;
            GuardedInvoke([&] { now = game::ReadSteerSetting(DocumentsGameDir()); });
            if (first || now.known != was.known || now.on != was.on || now.value != was.value || now.reverse != was.reverse) {
                if (now.known)
                    LogInfo("Steering camera rotation option of profile '{}': {} (value {:.2f}{})", now.profile, now.on ? "on" : "off", now.value,
                            now.reverse ? ", reversed" : "");
                else if (!first || was.known)
                    LogInfo("Steering camera rotation option: not read (no profile in the game's log yet, or its config_local.cfg not found)");
                std::lock_guard lock(steerMutex_);
                steerKnown_ = now.known;
                steerOn_ = now.on;
                steerValue_ = now.value;
                steerReverse_ = now.reverse;
                ++steerRead_;
                was = now;
                first = false;
            }
            for (int i = 0; i < 30 && active_.load(); ++i) Sleep(100);
        }
    });
    scanThread_ = std::thread([this] {
        GuardedInvoke([this] { gameMemory_.Scan(); });
    });
    active_.store(true);
    LogInfo("Initialisation complete (menu hotkeys {} and {}, air conditioning hotkey {})", FormatHotkey(config_.menuHotkey),
            FormatHotkey(config_.menuHotkey2), FormatHotkey(config_.acHotkey));
    return true;
}

void Plugin::Shutdown() {
    LogInfo("Shutting down");
    watchdog_.Stop();
    active_.store(false);
    if (scanThread_.joinable()) scanThread_.join();
    if (steerThread_.joinable()) steerThread_.join();
    // Switched off first, then left to drain, then removed: removing frees the trampolines a thread may still be running.
    DetachDevExtension(); // before the hooks drain: the input hooks stop calling the developer DLL
    vr::UnhookOpenVrPoses(); // (VR: the compositor's WaitGetPoses back to OpenVR's own)
    hooks::SetConstantShadow(false); // (no new map shadowed: an Unmap after the hooks go off would not reach the game's buffer)
    hooks::DisableAll();
    if (!hooks::WaitIdle(2000)) LogWarn("Some hooks were still executing after 2 s");
    hooks::RemoveAll();
    {
        // The session in three lines (no hook runs any more: the counts stand still): what a player's log ends with.
        LARGE_INTEGER now, freq;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&freq);
        const double minutes = sessionStartQpc_ && freq.QuadPart
                                   ? static_cast<double>(static_cast<std::uint64_t>(now.QuadPart) - sessionStartQpc_) / static_cast<double>(freq.QuadPart) / 60.0
                                   : 0.0;
        LogInfo("Session summary ({:.1f} min, {} hitches): water {}", minutes, stats_.hitches, rain_ ? rain_->SessionWaterReport() : std::string("n/a (no rain system)"));
        LogInfo("Session summary: frame structure {}", tracker_.SessionRenderReport());
        LogInfo("Session summary: plugin frames {}", PluginFramesText(true));
        FrameTimes all = frameTimesTotal_;
        all.Add(frameTimes_);
        LogInfo("Session summary: frame times {}", FrameTimesText(all));
        // A recording still waiting for its 2 s: written now; and the writer's thread done before the DLL can go.
        if (pendingRecording_.active) {
            pendingRecording_.active = false;
            WriteRecording(pendingRecording_.name, pendingRecording_.reason);
        }
        if (recordingThread_.joinable()) recordingThread_.join();
    }
    gameMemory_.ReleaseBadWeatherRain(); // (no present hook runs any more) the game's own rain intensities, should the game go on
    hooks::RestoreWndProc();
    hooks::SetGameInputBlocked(false);
    hooks::SetGameKeyboardBlocked(false);
    tracker_.Detach();
    washerSound_.Stop();
    airSound_.reset(); // stops its thread and closes the audio device before the DLL can go
    rain_.reset();
    overlay_.Shutdown();
    ReleaseBackBufferViews();
    if (context_) { context_->Release(); context_ = nullptr; }
    if (device_) { device_->Release(); device_ = nullptr; }
    if (adapter3_) { adapter3_->Release(); adapter3_ = nullptr; }
    swapChain_ = nullptr;
    telemetry_.Shutdown();
    LogInfo("Shutdown complete");
    Log::SetSink(nullptr);
    Log::Shutdown();
}

bool Plugin::InitDevice(IDXGISwapChain* sc) {
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(sc->GetDesc(&desc))) return false;
    // Only the game's main window (other swapchains: our dummy, overlays, VR mirrors).
    DWORD pid = 0;
    GetWindowThreadProcessId(desc.OutputWindow, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(desc.OutputWindow) || desc.BufferDesc.Width < 320) return false;
    ID3D11Device* dev = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || !dev) {
        // Not for good: another window of this process may present through a swap chain of its own (an overlay's, a helper's)
        // before the game's first frame, and the game's own Direct3D 11 swap chain comes after it.
        static bool logged = false;
        if (!logged) LogError("A swapchain of this process is not driven by Direct3D 11 (DX12/Vulkan backend?): left alone. The plugin only supports the DX11 renderer.");
        logged = true;
        return false;
    }
    device_ = dev;
    device_->GetImmediateContext(&context_);
    swapChain_ = sc;
    if (!reshadeLogged_) reshadeLogged_ = diag::LogReShade(); // (loaded after the plugin: an injector, an add-on loader)
    presentWidth_ = desc.BufferDesc.Width;
    presentHeight_ = desc.BufferDesc.Height;
    hwnd_ = desc.OutputWindow;
    LogInfo("Game swapchain: {}x{} {} buffers={} swap effect={} flags={:#x} window={:#x}", desc.BufferDesc.Width, desc.BufferDesc.Height,
            gfx::FormatName(desc.BufferDesc.Format), desc.BufferCount, static_cast<int>(desc.SwapEffect), desc.Flags,
            reinterpret_cast<std::uintptr_t>(hwnd_));
    IDXGIDevice* dxgiDev = nullptr;
    if (SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev)))) {
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(dxgiDev->GetAdapter(&adapter))) {
            DXGI_ADAPTER_DESC ad{};
            adapter->GetDesc(&ad);
            char name[128];
            WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof(name), nullptr, nullptr);
            // The vendor, the device and the driver's version too, and the processor: the reports of a frame rate lost with the plugin
            // on came from AMD cards and processors (2026-11-09 and 10), and a log that names neither cannot be compared with another.
            LARGE_INTEGER umd{};
            std::string driver = "unknown";
            if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)))
                driver = std::format("{}.{}.{}.{}", HIWORD(umd.HighPart), LOWORD(umd.HighPart), HIWORD(umd.LowPart), LOWORD(umd.LowPart));
            LogInfo("GPU: {} ({} MB VRAM), vendor {:#06x} device {:#06x}, driver {}, feature level {:#x}", name, ad.DedicatedVideoMemory >> 20, ad.VendorId,
                    ad.DeviceId, driver, static_cast<unsigned>(device_->GetFeatureLevel()));
            {
                int regs[4] = {};
                char brand[49] = {};
                __cpuid(regs, static_cast<int>(0x80000000u));
                if (static_cast<unsigned>(regs[0]) >= 0x80000004u)
                    for (int leaf = 0; leaf < 3; ++leaf) {
                        __cpuid(regs, static_cast<int>(0x80000002u) + leaf);
                        std::memcpy(brand + 16 * leaf, regs, 16);
                    }
                __cpuid(regs, 1);
                SYSTEM_INFO si{};
                GetSystemInfo(&si);
                std::string cpu = brand;
                cpu.erase(0, cpu.find_first_not_of(' '));
                LogInfo("CPU: {}, {} logical processors, SSE4.1 {}, AVX {}", cpu.empty() ? std::string("unknown") : cpu, si.dwNumberOfProcessors,
                        (regs[2] & (1 << 19)) ? "yes" : "no", (regs[2] & (1 << 28)) ? "yes" : "no");
            }
            // DXGI 1.4 (Windows 10): the process's video memory use against the budget the OS gives it (ReportPerformance).
            if (FAILED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3_)))) adapter3_ = nullptr;
            adapter->Release();
        }
        dxgiDev->Release();
    }

    if (!overlay_.Init(hwnd_, device_, context_)) LogError("Overlay unavailable");
    hooks::InputCallbacks ic;
    ic.onWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l, LRESULT* r) { return Plugin::Instance().OnWndProc(h, m, w, l, r); };
    ic.onDirectInputMouse = [](const hooks::MouseSample& s) { Plugin::Instance().overlay_.OnDirectInputMouse(s); };
    hooks::InstallWndProc(hwnd_, ic);

    tracker_.Attach(device_, context_);
    // Mid-frame events (inside the game's own D3D11 calls): grab the scene depth while it is still valid, and draw the
    // water into the finished scene right before the pass that upscales it and draws the HUD on top.
    auto rainFault = [this](unsigned long code, const char* where) {
        LogError("Exception {:#010x} in the rain renderer ({}); rain disabled for this session", code, where);
        stats_.lastError = "Rain renderer fault; rain disabled";
        rain_.reset();
    };
    tracker_.onSceneDepthReady = [this, rainFault](ID3D11Resource* depth) {
        if (!rain_ || !config_.enabled) return;
        unsigned long code = 0;
        if (!GuardedInvoke([&] { rain_->CaptureDepth(depth); }, &code)) rainFault(code, "depth capture");
    };
    tracker_.onBeforeFinalPass = [this, rainFault](ID3D11Resource* scene) {
        if (!rain_ || !config_.enabled) return;
        const game::TelemetrySnapshot t = telemetry_.Latest();
        // (asked into a headset and no eye picture in kVrNoEyeFrames pictures finished on the screen while driving: the game is not
        // in one - vrEyeSeen_. Counted with the game running only: in a headset every such frame draws its eyes' interface, while a
        // menu or a loading screen may draw none - counted there too, the first version gave the headset up at the main menu,
        // 11 s after the start, session a346.)
        if (vrMode_ && !vrEyeSeen_ && !t.paused && ++vrFramesNoEye_ >= kVrNoEyeFrames) {
            vrMode_ = false;
            tracker_.SetVr(false);
            rain_->SetVr(false);
            LogWarn("VR: the game was asked into a headset (-experimental_vr) and has drawn no eye picture in {} frames of driving: it is on the "
                    "screen (its own log says why - \"[openvr] Unable to init entrypoints\" where openvr_api.dll is not beside the game's exe, or "
                    "no runtime running); the water goes into the window",
                    vrFramesNoEye_);
        }
        unsigned long code = 0;
        // (each view where this frame put it: the game may render the side views in another order than the frame before)
        if (tracker_.Layout().Multi()) SendViewLayout(*rain_, tracker_.CurrentViews());
        if (!GuardedInvoke([&] { rain_->CompositeBeforeHud(scene, t, ActiveConfig(), stats_); }, &code)) rainFault(code, "before-HUD composite");
    };
    // VR: each eye's water into its eye texture, before the eye's interface (the design notes).
    tracker_.SetVr(vrMode_);
    tracker_.onBeforeEyeUi = [this, rainFault](int view, ID3D11Resource* eyeTexture) {
        vrEyeSeen_ = true; // (the game does draw eyes: in a headset for good)
        if (!rain_ || !config_.enabled) return;
        const game::TelemetrySnapshot t = telemetry_.Latest();
        unsigned long code = 0;
        // (the layout as published at the last Present, not this frame's so far: the eyes reach the window's mirror only after their
        // interface, so this frame has no places yet - sent here, the layout went single and back every frame, and the other eye's
        // depth copy and glass buffer were made anew 113 times a second, session s177h. The eyes keep their order from frame to frame.)
        if (!GuardedInvoke([&] { rain_->CompositeEye(view, eyeTexture, t, ActiveConfig(), stats_); }, &code)) rainFault(code, "VR eye composite");
    };
    tracker_.onDraw = [this](const hooks::DrawArgs& a, const gfx::PassState& p) {
        // Not with the plugin switched off: its glass buffer feeds nothing then, and replaying the game's glass draws is work on
        // the game's render thread (until 2026-11-09 it went on with the switch off).
        // (performance, 2026-11-17: outside a view's single-target pass OnGameDraw acts only for a debug tool - the mesh probe, the
        // highlight -: the call left out for the thousands of other draws a frame)
        const bool transparentScene = (p.mainView || p.sideView) && p.rtCount == 1;
        if (rain_ && config_.enabled && (transparentScene || rain_->WantsEveryDraw()))
            rain_->OnGameDraw(a, p.index, p.drawIndex, transparentScene, p.sideView ? p.view : -1);
    };
    tracker_.onViewDepthReady = [this, rainFault](int view, ID3D11Resource* depth) {
        if (!rain_ || !config_.enabled) return;
        unsigned long code = 0;
        if (!GuardedInvoke([&] { rain_->CaptureViewDepth(view, depth); }, &code)) rainFault(code, "side view depth capture");
    };
    tracker_.onViewGlassDrops = [this, rainFault](int view, UINT draw, ID3D11Buffer* constants, UINT first, UINT num) {
        if (!rain_ || !config_.enabled) return;
        unsigned long code = 0;
        if (!GuardedInvoke([&] { rain_->OnViewGlassDrops(view, draw, constants, first, num); }, &code)) rainFault(code, "side view drops copy");
    };
    tracker_.onGameGlassDrops = [this, rainFault](UINT draw, ID3D11Buffer* constants, UINT first, UINT num) {
        if (!rain_ || !config_.enabled) return;
        unsigned long code = 0;
        if (!GuardedInvoke([&] { rain_->OnGameGlassDrops(draw, constants, first, num); }, &code)) rainFault(code, "game blades copy");
    };
    // A bus's passenger windows not simulated ([Visual] BusPassengerWindows off): the game's own drops stay on them.
    tracker_.keepGameDrop = [this, rainFault]() {
        if (!rain_ || !config_.enabled) return false;
        bool keep = false;
        unsigned long code = 0;
        if (!GuardedInvoke([&] { keep = rain_->KeepGameDropDraw(); }, &code)) rainFault(code, "game drops on the passenger windows");
        return keep;
    };
    hooks::ContextCallbacks cb = tracker_.Callbacks();
    cb.onBeforeCopy = [](ID3D11Resource* dst, ID3D11Resource* src) { Plugin::Instance().OnGameCopy(dst, src); };
    cb.onWatchedCopy = [](ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src) { Plugin::Instance().OnWatchedCopy(c, dst, src); };
    // Reads the game's constant data inside its Map/Unmap: a fault there switches the reading off, never the game.
    cb.onConstantData = [](ID3D11Buffer*, const void* data, std::size_t size) {
        static std::atomic<bool> faulted{false};
        if (faulted.load(std::memory_order_relaxed)) return;
        unsigned long code = 0;
        if (!GuardedInvoke([&] { Plugin::Instance().OnConstantData(data, size); }, &code)) {
            faulted.store(true);
            LogError("Exception {:#010x} reading the game's constant data; that reading is off for this session", code);
        }
    };
    // Two switches for the developer's tests (empty files beside the DLL; never for players). A flush right before the hooks go
    // in leaves the context's table holding the functions of the one call after a flush - what a layer that flushes before
    // Present does (a player's log, 2026-11-10) - and "nofollow" keeps the hooks on those alone, as the code before that day
    // did: together they reproduce that player's dry glass, the flush alone shows the table being followed.
    {
        std::error_code ec;
        if (std::filesystem::exists(dir_ / L"RealisticRainPlugin.hooktest_nofollow", ec)) {
            hooks::SetTableFollowing(false);
            LogWarn("Test switch RealisticRainPlugin.hooktest_nofollow: the hooks stay on the functions the context's table holds now");
        }
        if (std::filesystem::exists(dir_ / L"RealisticRainPlugin.hooktest_oldread", ec)) {
            RainSystem::SetTestOldConstantsRead(true);
            LogWarn("Test switch RealisticRainPlugin.hooktest_oldread: the game's constants are read as before 2026-11-11");
        }
        if (std::filesystem::exists(dir_ / L"RealisticRainPlugin.hooktest_samefar", ec)) {
            RainSystem::SetTestSameFarPlane(true);
            LogWarn("Test switch RealisticRainPlugin.hooktest_samefar: every view's far plane counts as the same");
        }
        if (std::filesystem::exists(dir_ / L"RealisticRainPlugin.hooktest_nodevicecount", ec)) {
            deviceByCountOff_ = true;
            LogWarn("Test switch RealisticRainPlugin.hooktest_nodevicecount: the game's device is not looked for by the draw counts, only by its "
                    "raindrop shader bound on another context");
        }
        if (std::filesystem::exists(dir_ / L"RealisticRainPlugin.hooktest_flush", ec)) {
            context_->Flush();
            LogWarn("Test switch RealisticRainPlugin.hooktest_flush: the context was flushed before its hooks go in");
        }
        // The shadow of the game's constant buffers (hooks::SetConstantShadow): on from the start whatever the memory's speed (to
        // test it where that memory is fast), or never.
        if (std::filesystem::exists(dir_ / L"RealisticRainPlugin.hooktest_shadow", ec)) {
            shadowForced_ = 1;
            hooks::SetConstantShadow(true);
            LogWarn("Test switch RealisticRainPlugin.hooktest_shadow: the game's constant buffers are shadowed from the start");
        } else if (std::filesystem::exists(dir_ / L"RealisticRainPlugin.hooktest_noshadow", ec)) {
            shadowForced_ = -1;
            LogWarn("Test switch RealisticRainPlugin.hooktest_noshadow: the game's constant buffers are never shadowed");
        }
    }
    if (!hooks::InstallContextHooks(context_, cb)) LogWarn("Some context hooks failed; before-HUD injection may fall back to Present");
    LogGameFolderModules("at the first frame"); // what was loaded since the plugin started
    harness_.Configure(dir_);
    {
        std::error_code ec;
        harnessSwitch_ = std::filesystem::exists(dir_ / L"RealisticRainPlugin.harness", ec);
    }
    watchdog_.Start(GetCurrentThreadId()); // the presenting thread

    if (CreateRain(device_, context_) && acOn_) LogInfo("Air conditioning starts on (Climate AcStartsOn)");
    return true;
}

bool Plugin::CreateRain(ID3D11Device* device, ID3D11DeviceContext* context) {
    rain_ = std::make_unique<RainSystem>();
    rain_->SetStoreDirectory(dir_);
    // A test session running (the test scripts put this file beside the plugin before they start the game and take it away after):
    // the per-truck stores are the test ones from the first frame. The scripts used to switch only once the save had loaded
    // (harness `wiper_store test`), and what the plugin measured before went into the player's own stores - the test save's truck
    // there rewritten by every test session, and on 2026-11-12 with a windshield measured through a wrong camera.
    {
        std::error_code ec;
        if (std::filesystem::exists(dir_ / L"RealisticRainTestStores.flag", ec)) {
            rain_->UseTestWiperStore(true);
            LogInfo("Test session: the per-truck stores are the test ones (RealisticRainTestStores.flag)");
        }
    }
    RefreshActiveConfig();
    if (!rain_->Init(device, context, ActiveConfig())) {
        LogError("Rain renderer initialisation failed; rain disabled (overlay keeps working)");
        rain_.reset();
        return false;
    }
    rain_->SetAirConditioning(acOn_); // acOn_ starts as AcStartsOn
    rain_->SetVr(vrMode_);
    return true;
}

// The game drawing on another device than the one its frames are presented through. NVIDIA's Smooth Motion does it (measured
// 2026-11-11, Euro Truck Simulator 2 1.62, driver 32.0.16.2101): the game's Present goes to NvPresent64.dll, which copies the
// game's back buffer into a texture shared with a device of its own and presents twice a frame through that device's swap
// chain - at first from inside the game's call, later from a thread of its own, while the game already draws its next
// frame. The plugin takes its device from the swap chain it sees presented and followed that one: no draw of the game's, no
// scene depth, no water (players' reports, and "works with Smooth Motion off").
//
// So the plugin moves to the device the game draws on, and its frame runs where the game's ends on that device - as the
// layer takes the game's back buffer (a copy of a render target of the presented size into a shared texture), on the game's
// thread, before the copy: what the plugin draws then is in the picture handed over. The layer's own Present is no place
// to work on the game's device (the game may be drawing), so from then on it is only counted.
//
// The move, each step on the thread that owns what it touches:
//   LookForGameDevice (presenting thread)   an immediate context of another device draws the frames, four times and more what
//                                           the followed context draws (a layer such as ReShade may draw some there): watched
//   OnWatchedCopy (game's thread)           a hand-over is seen on it: kHandOverSeen
//   ReleasePresentingDevice (presenting)    the rain, the tracker and the panel let go of the presenting device: kReleased
//   AdoptGameDevice (game's thread)         at the next hand-over they start on the game's device: kGameDevice
// Nothing changes for a game presented through its own device: the followed context then draws the frame, and no other
// device's context out-draws it fourfold.
void Plugin::LookForGameDevice(std::uint64_t followedDraws) {
    // Told by content first (hooks/shader_hooks.h, 2026-11-15): the game's own raindrop shader, known by the digest of its
    // bytes, is bound on an immediate context that is not the followed one. The game draws there - no count is needed, a layer's
    // draws on the swap chain's device cannot hide it, and it is known from the game's first frame with that shader.
    std::uint64_t binds = 0;
    if (void* byShader = hooks::GameShaderContext(&binds)) {
        LogInfo("The game draws on another device than the one its frames are presented through: its raindrop shader, known by its content, is "
                "bound on that device's context ({} times so far; this Present was called through {}): looking for the moment its frame is handed over",
                binds, hooks::CallerModules());
        watchedContext_ = byShader;
        watchPresents_ = 0;
        otherSeen_ = nullptr;
        deviceMode_.store(kWatching, std::memory_order_release);
        hooks::WatchOtherContext(byShader);
        return;
    }
    if (deviceByCountOff_) return; // (a test of the content path alone: hooktest_nodevicecount)
    const hooks::OtherDrawing o = hooks::BusiestOtherContext();
    const bool sameAsBefore = o.context && o.context == otherSeen_;
    const std::uint64_t since = sameAsBefore ? o.draws - otherDrawsSeen_ : 0;
    otherSeen_ = o.context;
    otherDrawsSeen_ = o.draws;
    // An immediate context of another device that drew the frames of this stretch (some thirty draws a frame at least), and four
    // times what the followed context drew in it: a layer's few draws on the swap chain's device (ReShade's effects at Present) do not
    // make that device the game's, nor does a mod's small device beside the game's own.
    if (!sameAsBefore || !o.immediate || !o.otherDevice || since < 120u * 30u || since < 4u * followedDraws) return;
    LogInfo("The game draws on another device than the one its frames are presented through ({} draws there in the last 120 presents, {} on "
            "the followed context; this Present was called through {}): looking for the moment its frame is handed over",
            since, followedDraws, hooks::CallerModules());
    watchedContext_ = o.context;
    watchPresents_ = 0;
    deviceMode_.store(kWatching, std::memory_order_release);
    hooks::WatchOtherContext(o.context);
}

void Plugin::TestFollowWrongDevice(bool on) {
    const int mode = deviceMode_.load(std::memory_order_acquire);
    if (!context_ || mode >= kHandOverSeen || on == (wrongContext_ != nullptr)) return;
    hooks::PluginD3DScope scope;
    if (on) {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
        const HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 1, D3D11_SDK_VERSION, &wrongDevice_, nullptr, &wrongContext_);
        if (FAILED(hr) || !wrongContext_) {
            LogWarn("Harness: wrongdevice: no software device ({:#x})", static_cast<unsigned>(hr));
            return;
        }
        hooks::FollowContext(wrongContext_);
        LogInfo("Harness: wrongdevice on - the hooks follow a context of another device: the game's own draws count as another context's, as where "
                "a layer presents the game's frames through a device of its own");
        return;
    }
    hooks::WatchOtherContext(nullptr);
    hooks::FollowContext(context_);
    deviceMode_.store(kOneDevice, std::memory_order_release);
    watchedContext_ = nullptr;
    watchPresents_ = 0;
    otherDeviceRefusals_ = 0;
    otherDeviceWait_ = 0;
    otherSeen_ = nullptr;
    wrongContext_->Release();
    wrongDevice_->Release();
    wrongContext_ = nullptr;
    wrongDevice_ = nullptr;
    LogInfo("Harness: wrongdevice off - the hooks follow the game's context again");
}

// Whether a copy is the game's finished frame being taken to another device: a render target of the presented size, not
// shared itself, into a texture of that size that is shared.
bool Plugin::IsHandOver(ID3D11Resource* dst, ID3D11Resource* src) const {
    if (!dst || !src) return false;
    D3D11_RESOURCE_DIMENSION dim{};
    src->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return false;
    dst->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return false;
    constexpr UINT kShared = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    D3D11_TEXTURE2D_DESC s{}, d{};
    static_cast<ID3D11Texture2D*>(src)->GetDesc(&s);
    if (s.Width != presentWidth_.load(std::memory_order_relaxed) || s.Height != presentHeight_.load(std::memory_order_relaxed)) return false;
    if (!(s.BindFlags & D3D11_BIND_RENDER_TARGET) || (s.MiscFlags & kShared) || s.SampleDesc.Count != 1) return false;
    static_cast<ID3D11Texture2D*>(dst)->GetDesc(&d);
    return d.Width == s.Width && d.Height == s.Height && (d.MiscFlags & kShared) != 0;
}

// On the game's thread, inside a CopyResource of the watched context (before the copy runs).
void Plugin::OnWatchedCopy(ID3D11DeviceContext* context, ID3D11Resource* dst, ID3D11Resource* src) {
    const int mode = deviceMode_.load(std::memory_order_acquire);
    if (mode != kWatching && mode != kReleased) return;
    if (context != watchedContext_ || !IsHandOver(dst, src)) return;
    if (mode == kWatching) {
        int expected = kWatching;
        deviceMode_.compare_exchange_strong(expected, kHandOverSeen, std::memory_order_acq_rel);
        return;
    }
    unsigned long code = 0;
    if (!GuardedInvoke([&] { AdoptGameDevice(context); }, &code)) {
        LogError("Exception {:#010x} moving to the game's device; the plugin stays off for this session", code);
        deviceFailed_ = true;
    }
}

// On the presenting thread, at a Present: everything the plugin holds on the presenting device goes, on the thread that used it.
void Plugin::ReleasePresentingDevice() {
    hooks::PluginD3DScope scope;
    if (rain_) acOn_ = rain_->AirConditioning();
    rain_.reset();
    tracker_.Detach();
    overlay_.ReleaseDevice();
    ReleaseBackBufferViews();
    bbWidth_ = bbHeight_ = 0;
    if (context_) { context_->Release(); context_ = nullptr; }
    if (device_) { device_->Release(); device_ = nullptr; }
    // (the game's context stays watched, whatever happened to the watch meanwhile: its next hand-over is where the plugin starts
    // again - without it this mode has no way out)
    hooks::WatchOtherContext(watchedContext_);
    deviceMode_.store(kReleased, std::memory_order_release);
}

// On the game's thread, inside the hand-over copy: the plugin starts on the game's device. The frames run from the next
// hand-over on (OnGameCopy).
void Plugin::AdoptGameDevice(ID3D11DeviceContext* context) {
    ID3D11Device* dev = nullptr;
    context->GetDevice(&dev);
    if (!dev) return;
    hooks::PluginD3DScope scope;
    context->AddRef();
    context_ = context;
    device_ = dev;
    LogWarn("The game's frames are presented through another device than the one it draws on (a layer between the game and the screen, like a "
            "driver's frame generation): the plugin moved to the game's device {} (feature level {:#x}). Its frame runs as the game's back "
            "buffer is handed over ({}), the water and the panel are in the picture handed over",
            static_cast<void*>(device_), static_cast<unsigned>(device_->GetFeatureLevel()), hooks::CallerModules());
    if (!overlay_.UseDevice(device_, context_)) LogError("Overlay unavailable on the game's device");
    tracker_.Attach(device_, context_);
    hooks::FollowContext(context_);
    watchdog_.Stop();
    watchdog_.Start(GetCurrentThreadId());
    lastPresent_.QuadPart = 0;
    presentsAtFrame_ = presentsAtReport_ = layerPresents_.load(std::memory_order_relaxed);
    // (the looks that ended without a hand-over are history now: left standing, they told the water-fault monitor on every
    // frame of this mode that the game draws elsewhere - UpdateWaterFault)
    otherDeviceRefusals_ = 0;
    otherDeviceWait_ = 0;
    CreateRain(device_, context_);
    deviceMode_.store(kGameDevice, std::memory_order_release);
}

// On the game's thread, before a CopyResource of the followed context: the hand-over of a frame is where the plugin's frame runs.
void Plugin::OnGameCopy(ID3D11Resource* dst, ID3D11Resource* src) {
    if (deviceMode_.load(std::memory_order_relaxed) != kGameDevice || deviceFailed_ || !active_.load() || !IsHandOver(dst, src)) return;
    handOverBuffer_ = static_cast<ID3D11Texture2D*>(src);
    ++gameFrames_;
    unsigned long code = 0;
    if (!GuardedInvoke([&] { RunFrame(nullptr); }, &code)) {
        LogError("Exception {:#010x} in the plugin's frame on the game's device; the plugin stays off for this session", code);
        deviceFailed_ = true;
    }
    handOverBuffer_ = nullptr;
}

void Plugin::ReleaseBackBufferViews() {
    ReleaseFrameReferences();
    tracker_.SetBackBuffer(nullptr);
    if (rain_) rain_->ReleaseScreenResources();
}

// The back buffer and its view are re-acquired every frame: holding swap-chain buffers between frames delays the
// game's renderer teardown on exit (measured 88 s instead of 9 s).
void Plugin::ReleaseFrameReferences() {
    if (uiRtv_) { uiRtv_->Release(); uiRtv_ = nullptr; }
    if (backBuffer_) { backBuffer_->Release(); backBuffer_ = nullptr; }
}

bool Plugin::EnsureBackBufferViews(IDXGISwapChain* sc) {
    if (backBuffer_) return true; // (taken already this frame)
    if (handOverBuffer_) {
        backBuffer_ = handOverBuffer_; // the game's own back buffer, as it is handed over (RunFrame's caller holds it meanwhile)
        backBuffer_->AddRef();
    } else if (!sc || FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuffer_))) || !backBuffer_) {
        return false;
    }
    D3D11_TEXTURE2D_DESC td{};
    backBuffer_->GetDesc(&td);
    // No swap chain of the game's own to tell of a resize (kGameDevice): another size or format of its back buffer is one.
    if (handOverBuffer_ && bbWidth_ && (td.Width != bbWidth_ || td.Height != bbHeight_ || td.Format != bbFormat_)) {
        tracker_.SetBackBuffer(nullptr);
        if (rain_) rain_->ReleaseScreenResources();
    }
    bbWidth_ = td.Width;
    bbHeight_ = td.Height;
    bbFormat_ = td.Format;
    // (the UI's own view of the back buffer is made only in a frame the UI draws: DrawUi - 2026-11-17, performance: made and freed in
    // every frame, the panel closed and the plugin switched off included, for an overlay that then drew nothing)
    tracker_.SetBackBuffer(backBuffer_);
    // Re-acquired every frame: logged only when it changes.
    const bool changed = stats_.backBufferWidth != bbWidth_ || stats_.backBufferHeight != bbHeight_ || bbFormatLogged_ != bbFormat_;
    if (changed) {
        stats_.backBufferWidth = bbWidth_;
        stats_.backBufferHeight = bbHeight_;
        stats_.backBufferFormat = gfx::FormatName(bbFormat_);
        bbFormatLogged_ = bbFormat_;
        LogInfo("Back buffer {}x{} {}", bbWidth_, bbHeight_, stats_.backBufferFormat);
    }
    return true;
}

// With a temporal upscaler in the game (SnowyMoon's DLSS: SnowyDLSS5 makes DLSS SR from the tonemapped picture, render 1440x816 ->
// 2160x1224 at 1080p), the separate final pass's picture IS the upscaler's input: the water drawn there was taken into its history with
// the cabin's jitter and the scene's motion vectors - white specks standing, streaks smeared along the world's flow moving (session
// edl1, 2026-11-17; the user's "quando gira a câmera as gotas ficam se tremendo, como se não conseguissem acompanhar o movimento").
// Then the water goes in after it, into the back buffer before the HUD's first draw (FrameTracker::ForceHudFirstDraw), on the
// finished picture - the same place on the glass (edl1's Mask views alike). Looked for every 2 s: the upscaler's library loads when
// the game makes its feature.
void Plugin::UpdateHudPath() {
    const std::uint64_t now = GetTickCount64();
    if (!temporalUpscaler_ && now >= upscalerCheckAt_) {
        upscalerCheckAt_ = now + 2000;
        static const wchar_t* const kUpscalers[] = {L"nvngx_dlss.dll", L"libxess.dll", L"amd_fidelityfx_dx11.dll", L"amd_fidelityfx_dx12.dll",
                                                    L"ffx_fsr2_api_dx11_x64.dll", L"ffx_fsr2_api_x64.dll"};
        for (const wchar_t* m : kUpscalers) {
            if (!GetModuleHandleW(m)) continue;
            temporalUpscaler_ = true;
            LogInfo("A temporal upscaler is in the game ({}): the water goes in after it, into the back buffer before the HUD's first draw "
                    "(the separate final pass's picture is its input, and drops taken into its history smear in motion)",
                    std::filesystem::path(m).string());
            break;
        }
    }
    tracker_.ForceHudFirstDraw(hudPathMode_ == 1 || (hudPathMode_ == 0 && temporalUpscaler_));
}

// The UI's view of this frame's back buffer, made the first time this frame asks for it (DrawUi).
bool Plugin::EnsureUiView() {
    if (uiRtv_) return true;
    if (!backBuffer_ || !device_) return false;
    // The UI is drawn through a non-sRGB view so ImGui colours are not gamma-shifted.
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    switch (bbFormat_) {
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS: rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS: rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; break;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM; break;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
    default: rd.Format = bbFormat_; break;
    }
    if (const HRESULT hr = device_->CreateRenderTargetView(backBuffer_, &rd, &uiRtv_); FAILED(hr)) {
        // (with the device's removed reason: 0x887a0006 a GPU hang the driver reset - TDR -, 0x887a0007 the driver's own reset,
        // 0x887a0020 a driver fault; a player's crash of 2026-11-13 showed only that this failed)
        LogError("CreateRenderTargetView for the back buffer failed ({:#010x}; the device's removed reason {:#010x})", static_cast<unsigned>(hr),
                 static_cast<unsigned>(device_->GetDeviceRemovedReason()));
        uiRtv_ = nullptr;
        return false;
    }
    return true;
}

void Plugin::OnBeforeResize(IDXGISwapChain* sc) {
    if (sc != swapChain_) return;
    if (deviceMode_.load(std::memory_order_acquire) >= kReleased) return; // not the game's own swap chain: nothing of it is held
    hooks::PluginD3DScope scope;
    if (context_) context_->OMSetRenderTargets(0, nullptr, nullptr);
    // ResizeBuffers fails (DXGI_ERROR_INVALID_CALL) while any reference to a swap-chain buffer survives; the tracker's
    // pass reference outlives the game's binding when the game unbinds with ClearState.
    if (tracker_.ReleasePassReferences()) LogInfo("Resize: the frame tracker's reference to the back buffer was dropped");
    ReleaseBackBufferViews();
}

void Plugin::OnAfterResize(IDXGISwapChain* sc, HRESULT hr) {
    if (sc != swapChain_) return;
    DXGI_SWAP_CHAIN_DESC desc{};
    if (SUCCEEDED(hr) && SUCCEEDED(sc->GetDesc(&desc))) {
        presentWidth_ = desc.BufferDesc.Width;
        presentHeight_ = desc.BufferDesc.Height;
    }
    if (FAILED(hr)) LogWarn("ResizeBuffers failed ({:#x})", static_cast<unsigned>(hr));
    else LogInfo("Swap chain resized");
}

bool Plugin::OnWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT* result) {
    if (!active_.load()) return false;
    if (capture_ != HotkeyTarget::None && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN)) {
        const auto vk = static_cast<std::uint8_t>(wParam);
        if (vk == VK_ESCAPE) {
            capture_ = HotkeyTarget::None;
        } else if (!IsModifierVirtualKey(vk)) {
            Hotkey hk;
            hk.vk = vk;
            hk.ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            hk.shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            hk.alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
            const HotkeyTarget target = capture_;
            capture_ = HotkeyTarget::None;
            // The binding the target changes; a combination another binding holds is refused - another action's would never run,
            // and the panel's two hotkeys open the same panel, so one repeating the other is no second key.
            Hotkey* bound = &config_.menuHotkey;
            bool* wasDown = &hotkeyWasDown_;
            const char* name = "Menu";
            if (target == HotkeyTarget::AirConditioning) {
                bound = &config_.acHotkey;
                wasDown = &acHotkeyWasDown_;
                name = "Air conditioning";
            } else if (target == HotkeyTarget::MenuSecondary) {
                bound = &config_.menuHotkey2;
                wasDown = &hotkey2WasDown_;
                name = "Second menu";
            }
            if (target == HotkeyTarget::Washer) {
                bound = &config_.washerHotkey;
                wasDown = &washerHotkeyWasDown_;
                name = "Washer";
            }
            if (target == HotkeyTarget::CleanGlass) {
                bound = &config_.cleanHotkey;
                wasDown = &cleanHotkeyWasDown_;
                name = "Clean glass";
            }
            const char* clash = nullptr;
            if (bound != &config_.washerHotkey && hk == config_.washerHotkey) clash = "washer";
            else if (bound != &config_.cleanHotkey && hk == config_.cleanHotkey) clash = "clean glass";
            else if (bound != &config_.acHotkey && hk == config_.acHotkey) clash = "air conditioning";
            else if (bound != &config_.menuHotkey && hk == config_.menuHotkey) clash = "menu";
            else if (bound != &config_.menuHotkey2 && hk == config_.menuHotkey2) clash = "second menu";
            if (clash) {
                LogWarn("Hotkey {} refused: the {} hotkey already uses it", FormatHotkey(hk), clash);
            } else {
                *bound = hk;
                *wasDown = true; // do not fire with the key that was just assigned
                LogInfo("{} hotkey changed to {}", name, FormatHotkey(hk));
                SaveConfig();
            }
        }
        *result = 0;
        return true;
    }
    // ALT+key arrives as WM_SYSKEYDOWN; swallow it when it is one of our hotkeys so Windows does not beep or open menus.
    if (msg == WM_SYSKEYDOWN || msg == WM_KEYDOWN) {
        const auto vk = static_cast<std::uint8_t>(wParam);
        const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
        for (const Hotkey* hk : {&config_.menuHotkey, &config_.menuHotkey2, &config_.acHotkey, &config_.washerHotkey, &config_.cleanHotkey}) {
            if ((hk == &config_.washerHotkey || hk == &config_.cleanHotkey) && !config_.dirtEnabled) continue;
            if (hk == &config_.acHotkey && !config_.interiorFog) continue; // no air conditioning: not our key
            if (vk == hk->vk && alt == hk->alt && msg == WM_SYSKEYDOWN) {
                *result = 0;
                return true;
            }
        }
    }
    // A tester changed the menu hotkey twice in one session and heard the beep each time the panel opened (2026-11-04).
    if (msg == WM_SYSCHAR && (IsAltCharOf(config_.menuHotkey, wParam) || IsAltCharOf(config_.menuHotkey2, wParam) ||
                              (config_.interiorFog && IsAltCharOf(config_.acHotkey, wParam)) ||
                              (config_.dirtEnabled && IsAltCharOf(config_.washerHotkey, wParam)))) {
        *result = 0;
        return true;
    }
    return overlay_.HandleWndProc(hwnd, msg, wParam, lParam, result);
}

// True once when the hotkey goes down (an edge), with the game window in front. `wasDown` is the key's state last frame.
bool Plugin::HotkeyPressed(const Hotkey& hk, bool& wasDown) {
    if (!hk.Valid()) {
        wasDown = false;
        return false;
    }
    const bool keyDown = (GetAsyncKeyState(hk.vk) & 0x8000) != 0;
    const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
    const bool down = keyDown && HotkeyMatches(hk, hk.vk, ctrl, shift, alt);
    const bool pressed = down && !wasDown;
    if (pressed) {
        // Hide the main key from the game while it is held so e.g. ALT+R does not also trigger the game's R binding.
        // DirectInput's code of a key is its scan code, with 0x80 added for the extended keys (INSERT is 0xD2, the numeric pad's
        // 0 is 0x52): without that the game still got INSERT, HOME, DELETE, the arrows... Keys with other prefixes are left alone.
        // (NUM LOCK and PAUSE are the two the rule does not hold for: DirectInput has them at 0x45 and 0xC5)
        UINT scan = MapVirtualKeyW(hk.vk, MAPVK_VK_TO_VSC_EX);
        if (hk.vk == VK_NUMLOCK) scan = 0x45;
        else if (hk.vk == VK_PAUSE) scan = 0xC5;
        else scan = (scan >> 8) == 0xE0 ? ((scan & 0x7F) | 0x80) : ((scan >> 8) == 0 ? scan : 0);
        if (scan) hooks::SuppressKeyUntilReleased(static_cast<std::uint8_t>(scan));
    }
    wasDown = keyDown;
    return pressed;
}

namespace {
double WipeClock() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
void SendScan(unsigned short scan, bool up) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = scan;
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (up ? KEYEVENTF_KEYUP : 0);
    SendInput(1, &in, sizeof(in));
}
} // namespace

void Plugin::RefillWasher() {
    if (rain_) rain_->RefillWasher();
}

int Plugin::WasherWater() const { return rain_ ? rain_->WasherWater() : 0; }

void Plugin::CleanGlass() {
    if (rain_) rain_->CleanGlass();
}

void Plugin::NewCrack() {
    if (rain_) rain_->NewCrack();
}

void Plugin::SoilGlass() {
    if (rain_) rain_->Soil();
}

// The washer's wipers: the game's wiper key is pressed until the lever is on, a few passes go by, and it is pressed until the
// telemetry says off again. Nothing when the driver already has them on.
const game::GameKeys& Plugin::Keys() {
    const unsigned long long now = GetTickCount64();
    if (keysReadAt_ == 0 || now - keysReadAt_ > 4000) {
        keysReadAt_ = now;
        PWSTR docs = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)))
            keys_ = game::ReadGameKeys(std::filesystem::path(docs) / game::CurrentInfo().documentsFolder);
        CoTaskMemFree(docs);
    }
    return keys_;
}

void Plugin::StartAutoWipe() {
    if (!config_.washerWipes) return;
    // The game has no keyboard key on the wipers: pressing another would open something else (GFX's clipboard on P).
    if (Keys().read && Keys().wiperVk == 0) {
        LogInfo("Washer: the game has no keyboard key on the wipers - none is pressed");
        return;
    }
    const double now = WipeClock();
    if (wipeStage_ == 1 || wipeStage_ == 2) {
        wipeEnd_ = now + 4.5;
        return;
    }
    if (telemetry_.Latest().wipers) {
        if (wipeStage_ == 3) wipeStage_ = 2, wipeEnd_ = now + 4.5;
        return;
    }
    wipeStage_ = 1;
    wipeTaps_ = 0;
    // (from the glass's foot the drops are left a moment to show and start running before the blades come)
    const double delay = config_.washerNozzle == WasherNozzle::Blades ? 0.0 : 1.5;
    wipeNext_ = now + delay;
    wipeEnd_ = now + delay + 4.5;
}

void Plugin::RunAutoWipe() {
    const double now = WipeClock();
    if (wipeScan_ != 0) {
        if (now >= wipeRelease_) {
            SendScan(wipeScan_, true);
            wipeScan_ = 0;
        }
        return;
    }
    if (wipeStage_ == 0 || now < wipeNext_) return;
    const game::TelemetrySnapshot t = telemetry_.Latest();
    if (t.paused || GetForegroundWindow() != hwnd_) return;
    // (the washer's own ALT still held would make it ALT+P)
    if ((GetAsyncKeyState(VK_MENU) | GetAsyncKeyState(VK_CONTROL) | GetAsyncKeyState(VK_SHIFT)) & 0x8000) return;
    auto tap = [&] {
        const unsigned vk = keys_.wiperVk != 0 ? keys_.wiperVk : config_.wiperKey.vk;
        wipeScan_ = static_cast<unsigned short>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
        if (wipeScan_ != 0) SendScan(wipeScan_, false);
        wipeRelease_ = now + 0.08;
    };
    if (wipeStage_ == 1) {
        if (wipeTaps_ < 2) {
            tap();
            ++wipeTaps_;
            wipeNext_ = now + 0.35;
        } else if (t.wipers) {
            wipeStage_ = 2;
        } else if (now > wipeEnd_ - 3.0) {
            LogInfo("Washer: the wipers did not come on with [Dirt] WiperKey - set it to the game's wiper key");
            wipeStage_ = 0;
        }
    } else if (wipeStage_ == 2) {
        if (now >= wipeEnd_) wipeStage_ = 3, wipeTaps_ = 0;
    } else if (t.wipers && wipeTaps_ < 6) {
        tap();
        ++wipeTaps_;
        wipeNext_ = now + 0.5;
    } else {
        wipeStage_ = 0;
    }
}

void Plugin::PollHotkey() {
    RunAutoWipe();
    // The keyboard is the plugin's only while a hotkey is being changed (else the game's, the panel open or not: input_hooks.h).
    hooks::SetGameKeyboardBlocked(capture_ != HotkeyTarget::None);
    if (capture_ != HotkeyTarget::None || GetForegroundWindow() != hwnd_) {
        if (capture_ == HotkeyTarget::None) hotkeyWasDown_ = hotkey2WasDown_ = acHotkeyWasDown_ = washerHotkeyWasDown_ = cleanHotkeyWasDown_ = false;
        return;
    }
    // The panel's two hotkeys (MenuHotkey, and MenuHotkey2: CTRL+SHIFT+R by default), each with its own edge; the panel toggles
    // once when both fire in one frame, and a second one bound like the first is not read twice.
    const bool menuPressed = HotkeyPressed(config_.menuHotkey, hotkeyWasDown_);
    const bool menu2Pressed = !(config_.menuHotkey2 == config_.menuHotkey) && HotkeyPressed(config_.menuHotkey2, hotkey2WasDown_);
    if (menuPressed || menu2Pressed) overlay_.Toggle();
    if (config_.dirtEnabled && !(config_.cleanHotkey == config_.washerHotkey) && !(config_.cleanHotkey == config_.menuHotkey) &&
        HotkeyPressed(config_.cleanHotkey, cleanHotkeyWasDown_) && rain_) {
        rain_->CleanGlass();
        LogInfo("Glass washed ({})", FormatHotkey(config_.cleanHotkey));
    }
    // The washer's key is the plugin's only while the dirty glass is on.
    if (!config_.dirtEnabled || config_.washerHotkey == config_.menuHotkey || config_.washerHotkey == config_.menuHotkey2 ||
        (config_.interiorFog && config_.washerHotkey == config_.acHotkey)) {
        washerHotkeyWasDown_ = false;
    } else if (HotkeyPressed(config_.washerHotkey, washerHotkeyWasDown_) && rain_) {
        if (config_.washerTank && !rain_->UseWasherWater()) {
            LogInfo("Washer: the reservoir is empty - refuel or use the panel's button");
            return;
        }
        rain_->Wash();
        if (config_.washerSound)
            washerSound_.Play(config_.washerNozzle == WasherNozzle::Blades ? 2.2 : 1.6, config_.washerVolume);
        StartAutoWipe();
        LogInfo("Washer ({})", FormatHotkey(config_.washerHotkey));
    }
    // Without the interior fog (Climate InteriorFog, off by default) there is no air conditioning: its key is the game's alone.
    if (!config_.interiorFog) {
        acHotkeyWasDown_ = false;
        return;
    }
    // A hand-edited .cfg may bind both to one combination: the menu keeps it.
    const bool acShared = config_.acHotkey == config_.menuHotkey || config_.acHotkey == config_.menuHotkey2;
    bool acPressed = HotkeyPressed(config_.acHotkey, acHotkeyWasDown_);
    if (acPressed && !acShared) SetAirConditioning(!AirConditioning(), FormatHotkey(config_.acHotkey));
}

float Plugin::FogHintAlpha() const {
    if (fogHintLeft_ <= 0.0) return 0.0f;
    return static_cast<float>(std::clamp(std::min(fogHintLeft_, kFogHintSeconds - fogHintLeft_) / kFogHintFade, 0.0, 1.0));
}

void Plugin::ShowFogHint() { fogHintLeft_ = kFogHintSeconds; }

// Once a frame, after the rain's frame ran: is the water that should be on the glass missing, and since when?
// "Should be": the simulation exists and is on, the game runs (not paused, a vehicle known). The frames that count are those
// whose water was not drawn for a reason that is no choice or state of the player's (RainSystem::WaterOutcomeIsFault: no scene
// depth, the projection unknown, no picture, nothing to draw); the camera outside the cab, a dry glass at rest, a pause and
// the like neither count nor clear it at once (a fault that lasts shows in every frame the water is tried).
void Plugin::UpdateWaterFault(double dt) {
    if (!config_.welcomeSeen && !welcomeOpened_ && lastTelemetry_.sdkActive && lastTelemetry_.hasTruckConfig) {
        welcomeOpened_ = true; // (the first run: the guide shows itself in the cab)
        SetPanelOpen(true);
    }
    if (waterFaultTruck_ != lastTelemetry_.truckId) { // (whether the game draws raindrops in this vehicle is not known yet)
        waterFaultTruck_ = lastTelemetry_.truckId;
        waterFaultMonitor_.OnVehicleChanged();
    }
    sim::WaterFrame f;
    f.dt = dt;
    f.owed = rain_ && rain_->Ok() && config_.enabled && lastTelemetry_.sdkActive && !lastTelemetry_.paused && lastTelemetry_.hasTruckConfig;
    const int outcome = f.owed ? rain_->LastWaterOutcome() : 0;
    f.faultKind = RainSystem::WaterFaultKind(outcome);
    f.drawn = outcome == 1 || outcome == 2; // (before the HUD, at Present: RainSystem::LastWaterOutcome)
    // The game drew its own raindrops on the cab's glass in this frame: its raindrop shader, known by its content, was bound on
    // the followed context (hooks/shader_hooks.h).
    const std::uint32_t dropBinds = hooks::TakeRaindropBinds();
    stats_.gameRaindropBinds = static_cast<int>(dropBinds);
    f.gameDrewRaindrops = dropBinds > 0;
    // The game draws on another device's context: told from the move's own state, by the game's shader bound there, and from
    // what the hooks counted (the players' logs of 2026-11-10 to 12).
    // (not once the plugin lives on the game's device: there the game draws on the followed context by definition)
    const hooks::OtherDrawing other = hooks::BusiestOtherContext();
    const int mode = deviceMode_.load(std::memory_order_relaxed);
    f.elsewhere = mode != kGameDevice && (mode == kWatching || otherDeviceRefusals_ > 0 || hooks::GameShaderContext() != nullptr ||
                                          (other.context && other.otherDevice && other.immediate && stats_.gameDraws < 8));
    const sim::WaterFaultMonitor::Change change = waterFaultMonitor_.Step(f);
    if (change.started) {
        const sim::WaterFaultReason reason = waterFaultMonitor_.Reason();
        LogWarn("Water that should be on the glass is not drawn ({}; {:.0f} s in a row): the game's own raindrops are no longer left out "
                "meanwhile, the panel's status line says why, and the player is told on the screen after {:.0f} s",
                reason == sim::WaterFaultReason::OtherDevice    ? "the game draws through another device than the one its frames are presented through"
                : reason == sim::WaterFaultReason::NoDepth      ? "the scene depth is not found"
                : reason == sim::WaterFaultReason::NoProjection ? "the camera's projection is not found"
                : reason == sim::WaterFaultReason::NoPicture    ? "the picture cannot be drawn on"
                                                                : "nothing to draw",
                waterFaultMonitor_.FaultSeconds(), sim::WaterFaultMonitor::kNoticeAfter);
    }
    if (change.ended) LogInfo("Water drawn again: the game's own raindrops are left out as set (Glass.GameDrops)");
    if (change.noticeShown)
        LogInfo("Water notice shown to the player (reason {}, {} of {} this session)", static_cast<int>(waterFaultMonitor_.NoticeReason()),
                waterFaultMonitor_.Notices(), sim::WaterFaultMonitor::kNoticesMax);
}

void Plugin::SetAirConditioning(bool on, const std::string& source) {
    if (on && !config_.interiorFog) {
        LogInfo("Air conditioning not switched on ({}): the interior fog is not enabled (Climate InteriorFog)", source);
        return;
    }
    acOn_ = on;
    fogHintDone_ = true; // the player knows the switch
    if (rain_) rain_->SetAirConditioning(on);
    LogInfo("Air conditioning {} ({})", on ? "on" : "off", source);
}

bool Plugin::AirConditioning() const { return config_.interiorFog && (rain_ ? rain_->AirConditioning() : acOn_); }

void Plugin::PollConfigFile() {
    if (!config_.hotReload) return;
    std::error_code ec;
    const auto t = std::filesystem::last_write_time(cfgPath_, ec);
    if (ec || t == cfgWriteTime_) return;
    cfgWriteTime_ = t;
    if (cfgRetry_ == 0) LogInfo("Configuration file changed on disk; reloading");
    ReloadConfig();
}

bool Plugin::SaveConfig() {
    std::string err;
    const bool saved = rr::SaveConfig(cfgPath_, config_, &err);
    if (saved) {
        std::error_code ec;
        cfgWriteTime_ = std::filesystem::last_write_time(cfgPath_, ec);
        LogDebug("Configuration saved");
    } else {
        LogError("Saving configuration failed: {}", err);
        stats_.lastError = "Saving configuration failed: " + err;
    }
    ApplyConfigSideEffects();
    return saved;
}

void Plugin::ReloadConfig() {
    // Caught empty or unreadable (an editor that empties the file and then writes it; a file held by another program): the
    // settings in use stand - read as it is, every setting went back to its default until the next change of the file.
    std::error_code sizeEc, existsEc;
    const auto size = std::filesystem::file_size(cfgPath_, sizeEc);
    if (!sizeEc && size == 0) {
        LogWarn("Configuration file is empty; the settings in use are kept");
        return;
    }
    Config fresh;
    const ConfigLoadResult r = LoadConfig(cfgPath_, fresh);
    if (!r.fileExisted && std::filesystem::exists(cfgPath_, existsEc)) {
        // Held by another program for a moment (an editor saving it, a scanner): read again on the next polls - its write time
        // will not change when it is let go - for a few hundred of them, then left until the file changes.
        if (cfgRetry_ == 0) LogWarn("Configuration file could not be read; the settings in use are kept and it is read again shortly");
        if (++cfgRetry_ <= 600) cfgWriteTime_ = {};
        return;
    }
    cfgRetry_ = 0;
    if (!r.fileExisted) {
        LogWarn("Configuration file missing; recreating it with current values");
        SaveConfig();
        return;
    }
    for (const auto& w : r.warnings) LogWarn("Config: {}", w);
    UseGameRainAndNewWater(fresh);
    config_ = fresh;
    std::error_code ec;
    cfgWriteTime_ = std::filesystem::last_write_time(cfgPath_, ec);
    ApplyConfigSideEffects();
    LogInfo("Configuration reloaded");
}

void Plugin::ApplyConfigSideEffects() {
    Log::SetLevel(ParsedLevel(config_.logLevel));
    RefreshActiveConfig();
    if (rain_) rain_->ApplyConfig(ActiveConfig());
}

void Plugin::RefreshActiveConfig() {
    if (!config_.defaultTabs.empty()) ui::ApplyDefaultTabs(config_, activeConfig_);
    else if (scheduleOwns_) activeConfig_ = config_; // (assigned in place: no allocation once its strings are large enough)
    if (scheduleOwns_) {
        // The rain schedule drives the game's rain: the glass follows the game's (the world and the glass never disagree), and where
        // the game's cannot be read, the schedule's own.
        activeConfig_.rainSource = RainSource::Game;
        activeConfig_.intensity = static_cast<float>(scheduleState_.intensity);
    }
}

void Plugin::QueueConsoleCommand(std::string command) {
    std::lock_guard lock(commandMutex_);
    commands_.push_back(std::move(command));
}

void Plugin::RequestFrameCapture(int frames) { tracker_.RequestCapture(frames, dir_ / L"RealisticRainPlugin.frames.txt"); }

void Plugin::OnConstantData(const void* data, std::size_t size) {
    // (not while the plugin is switched off: session 142v read them for 0.115 ms a frame with nothing drawn)
    if (rain_ && config_.enabled) rain_->OnGameConstantData(data, size);
}

void Plugin::ApplyWeatherPreset(WeatherPreset preset) {
    // The rain page's four presets (2026-11-17, the user: "Remove esse game weather e só coloca as opções Clear, Cloudy, Rain e Storm
    // que só alteram o valor do game rain e do intensity ... o skybox vai pra um de chuva a cada clicada, sorteando"): each sets the
    // manual intensity - the game's rain is held at it (OnPresent: HoldBadWeatherRain, the manual rain's request and hold) - and the
    // game's sky: fair weather with a clear or an overcast sky, or bad weather with a rain sky drawn at random on each click. Moving
    // the intensity by hand afterwards makes it Custom (the panel). The old weather control and its Auto and Custom tiles are gone.
    float intensity = 0.0f;
    switch (preset) {
    case WeatherPreset::Clear:
    case WeatherPreset::Cloudy: intensity = 0.0f; break;
    case WeatherPreset::Rain: intensity = kPresetRainIntensity; break;
    case WeatherPreset::Storm: intensity = 1.0f; break;
    default: return; // (Auto and Custom are no tiles any more)
    }
    config_.weatherPreset = preset;
    config_.rainSource = RainSource::Manual;
    config_.intensity = intensity;
    RefreshActiveConfig();
    TakeWeatherByHand(ToString(preset)); // (above the rain schedule, until its next change)
    if (InMultiplayer()) {
        LogWarn("Weather preset {}: the plugin's rain at {:.2f}; {} detected, so the game's own weather is left as it is", ToString(preset), intensity,
                game::MultiplayerLoaded() ? "TruckersMP" : "the game's own multiplayer (Convoy)");
        SaveConfig();
        return;
    }
    const bool rainy = intensity > 0.0f;
    int sky = 0;
    if (rainy) {
        // (a rain sky drawn at random, never the last one twice in a row; ten of the bad weather's skies - the old Rain and Storm
        // presets used 3 and 9, and 20 were taken in the user's save on 2026-11-10)
        presetSkySeed_ = presetSkySeed_ * 6364136223846793005ull + 1442695040888963407ull + GetTickCount64();
        sky = static_cast<int>((presetSkySeed_ >> 33) % kPresetRainSkies);
        if (sky == lastPresetSky_) sky = (sky + 1 + static_cast<int>((presetSkySeed_ >> 13) % (kPresetRainSkies - 1))) % kPresetRainSkies;
        lastPresetSky_ = sky;
    } else {
        sky = preset == WeatherPreset::Cloudy ? 5 : 0;
    }
    // Clear and Cloudy: fair weather the game does not roll away, and no rain request of the manual rain left to send its own. Rain and
    // Storm: bad weather held, the request told the bad weather was sent here (its own would come after the sky and take another).
    QueueConsoleCommand(rainy ? "uset g_bad_weather_factor 1" : "uset g_bad_weather_factor 0");
    QueueConsoleCommand(rainy ? "g_set_weather 1" : "g_set_weather 0");
    QueueConsoleCommand(std::format("g_set_skybox {}", sky));
    if (rainy) {
        weatherRequest_.Start(true);
        weatherByManual_ = true;
    } else {
        weatherRequest_.Stop();
        weatherByManual_ = false;
    }
    LogInfo("Weather preset {}: intensity {:.2f}, {} weather, sky {}{}", ToString(preset), intensity, rainy ? "bad" : "fair", sky,
            rainy ? " (drawn at random)" : "");
    SaveConfig();
}

bool Plugin::RequestGameWeather(WeatherPreset preset) {
    weatherRequest_.Stop();
    if (InMultiplayer()) {
        LogWarn("{} detected: the plugin never changes the game weather in multiplayer",
                game::MultiplayerLoaded() ? "TruckersMP" : "The game's own multiplayer (Convoy)");
        return false;
    }
    // g_set_weather: even = nice, odd = bad. Without a flag the change is immediate (measured: the game's rain at 0.34
    // within 15 s); with "i" nothing changed within 90 s. g_bad_weather_factor keeps the chosen state from being
    // re-rolled immediately (0 = never rain, 1 = always rain).
    switch (preset) {
    case WeatherPreset::Clear:
        QueueConsoleCommand("uset g_bad_weather_factor 0");
        QueueConsoleCommand("g_set_weather 0");
        QueueConsoleCommand("g_set_skybox 0");
        break;
    case WeatherPreset::Cloudy:
        QueueConsoleCommand("uset g_bad_weather_factor 0");
        QueueConsoleCommand("g_set_weather 0");
        QueueConsoleCommand("g_set_skybox 5");
        break;
    case WeatherPreset::Rain:
        QueueConsoleCommand("uset g_bad_weather_factor 1");
        QueueConsoleCommand("g_set_weather 1");
        QueueConsoleCommand("g_set_skybox 3");
        break;
    case WeatherPreset::Storm:
        QueueConsoleCommand("uset g_bad_weather_factor 1");
        QueueConsoleCommand("g_set_weather 1");
        QueueConsoleCommand("g_set_skybox 9");
        break;
    case WeatherPreset::Auto:
        QueueConsoleCommand("uset g_bad_weather_factor 0.07");
        break;
    case WeatherPreset::Custom:
        break;
    }
    // Rain asked for is checked against the game's own rain, and another bad weather asked for when none comes (OnPresent).
    if (preset == WeatherPreset::Rain || preset == WeatherPreset::Storm) {
        weatherRequest_.Start(true);
        weatherByManual_ = false;
    }
    return true;
}

// ---- the rain schedule (the design notes; the logic in src/simulation/rain_schedule.h, game_clock.h and
// weather_director.h, unit tested; here only the file, the game's readings in and the commands and the hold out)

bool Plugin::InMultiplayer() const { return game::MultiplayerLoaded() || lastTelemetry_.multiplayerTimeOffset != 0; }

void Plugin::LoadSchedule(bool atStart) {
    std::error_code ec;
    if (!std::filesystem::exists(schedulePath_, ec)) {
        if (!atStart && schedule_.enabled) LogInfo("Rain schedule: {} is gone; the schedule is off", schedulePath_.filename().string());
        else if (atStart) LogInfo("Rain schedule: no {} (off)", schedulePath_.filename().string());
        schedule_ = sim::RainSchedule{};
        scheduleSettled_ = schedule_;
        scheduleEditPending_ = false;
        scheduleWriteTime_ = {};
        return;
    }
    std::string text;
    {
        std::ifstream in(schedulePath_, std::ios::binary);
        if (in) text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if (!in && !in.eof()) text.clear();
    }
    scheduleWriteTime_ = std::filesystem::last_write_time(schedulePath_, ec);
    if (text.empty()) {
        // (an editor that empties the file before writing it, a file held by another program: the schedule in use stands)
        LogWarn("Rain schedule: {} is empty or could not be read; the schedule in use is kept", schedulePath_.filename().string());
        return;
    }
    sim::ScheduleParse parsed = sim::ParseSchedule(text);
    for (const auto& w : parsed.warnings) LogWarn("Rain schedule: {}", w);
    if (parsed.seedAuto) {
        LARGE_INTEGER c;
        QueryPerformanceCounter(&c);
        parsed.schedule.seed = static_cast<std::uint32_t>(c.QuadPart ^ (c.QuadPart >> 29) ^ GetCurrentProcessId()) | 1u;
    }
    schedule_ = std::move(parsed.schedule);
    scheduleSettled_ = schedule_; // (a file read is taken at once)
    scheduleEditPending_ = false;
    scheduleOverrideUntil_ = -1.0; // (a weather chosen by hand stood until a change of the old schedule, maybe on another clock)
    int on = 0;
    for (const auto& s : schedule_.slots) on += s.enabled ? 1 : 0;
    LogInfo("Rain schedule: {}, {} clock, {} of {} slots on, outside them {}{}", schedule_.enabled ? "on" : "off",
            schedule_.clock == sim::ScheduleClock::Pc ? "the PC's" : "the game's", on, schedule_.slots.size(),
            schedule_.outside == sim::OutsideSlots::Dry ? "dry" : "the game's own weather", parsed.seedAuto ? "; a new seed written to the file" : "");
    if (parsed.seedAuto) SaveSchedule();
}

void Plugin::PollScheduleFile() {
    if (!config_.hotReload || schedulePath_.empty()) return;
    std::error_code ec;
    const auto t = std::filesystem::last_write_time(schedulePath_, ec);
    if (ec) {
        if (scheduleWriteTime_ != std::filesystem::file_time_type{}) LoadSchedule(false); // gone
        return;
    }
    if (t == scheduleWriteTime_) return;
    LogInfo("Rain schedule file changed on disk; reloading");
    LoadSchedule(false);
}

bool Plugin::SaveSchedule() {
    // (an edit: the weather follows it once the edits have stopped for kScheduleSettleS - StepSchedule)
    scheduleEditPending_ = true;
    scheduleEditAt_ = SessionSeconds();
    const std::string text = sim::SerializeSchedule(schedule_);
    auto tmp = schedulePath_;
    tmp += L".tmp";
    {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        if (!o) {
            LogError("Rain schedule: cannot write {}", tmp.string());
            return false;
        }
        o.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!o) {
            LogError("Rain schedule: writing {} failed", tmp.string());
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, schedulePath_, ec);
    if (ec) {
        std::filesystem::copy_file(tmp, schedulePath_, std::filesystem::copy_options::overwrite_existing, ec);
        std::error_code removeEc;
        std::filesystem::remove(tmp, removeEc);
        if (ec) {
            LogError("Rain schedule: saving {} failed: {}", schedulePath_.string(), ec.message());
            return false;
        }
    }
    scheduleWriteTime_ = std::filesystem::last_write_time(schedulePath_, ec);
    return true;
}

std::optional<sim::UpcomingRain> Plugin::ScheduleNext(bool onlyHappening) const {
    if (stats_.schedule.minutes < 0.0) return std::nullopt;
    return sim::NextRain(ScheduleInUse(), stats_.schedule.minutes, onlyHappening);
}

void Plugin::TakeWeatherByHand(const char* what) {
    if (!scheduleOwns_ || stats_.schedule.minutes < 0.0) return;
    // The rain schedule drives the weather: a weather chosen by hand stands until its next change, as on a thermostat (plan 6.10).
    scheduleOverrideUntil_ = sim::NextChange(ScheduleInUse(), stats_.schedule.minutes).value_or(stats_.schedule.minutes + sim::kDayMinutes);
    scheduleOwns_ = false;
    LogInfo("Schedule: the weather {} chosen by hand stands until {} (the schedule's next change)", what, sim::MomentText(scheduleOverrideUntil_));
}

void Plugin::ResumeSchedule() {
    if (scheduleOverrideUntil_ < 0.0) return;
    scheduleOverrideUntil_ = -1.0;
    LogInfo("Schedule: the schedule drives the weather again (resumed by hand)");
}

void Plugin::SetScheduleTest(std::optional<sim::RainSchedule> schedule) {
    scheduleTest_ = std::move(schedule);
    scheduleForceJump_ = true;
    scheduleOverrideUntil_ = -1.0; // (a moment of the old schedule)
}

void Plugin::SetScheduleSpeed(double speed) {
    scheduleSpeed_ = std::clamp(std::isfinite(speed) ? speed : 1.0, 1.0, 1000.0);
    scheduleSpeedOffset_ = 0.0;
    scheduleForceJump_ = true;
}

void Plugin::SetScheduleFakePcClock(std::optional<double> minutes) {
    scheduleFakePc_ = minutes;
    scheduleFakePcSetAt_ = SessionSeconds();
    scheduleForceJump_ = true;
}

bool Plugin::StepSchedule(double dt, const GameMemoryStatus& mem) {
    RuntimeStats::Schedule& ss = stats_.schedule;
    // (the panel's edits, once they have stopped: scheduleSettled_)
    if (scheduleEditPending_ && SessionSeconds() - scheduleEditAt_ >= kScheduleSettleS) {
        scheduleSettled_ = schedule_;
        scheduleEditPending_ = false;
    }
    const sim::RainSchedule& s = ScheduleInUse();
    const game::TelemetrySnapshot& t = lastTelemetry_;
    const bool pc = s.clock == sim::ScheduleClock::Pc;
    if (pc != scheduleClockPc_) {
        // Another clock: read from its first moment, as after a load.
        scheduleClockPc_ = pc;
        gameClock_.Reset();
        pcClock_.Reset();
        scheduleSpeedOffset_ = 0.0;
        scheduleLastClock_ = -1.0;
        scheduleOverrideUntil_ = -1.0; // (a moment on the other clock)
    }
    const bool gameRuns = t.sdkActive && !t.paused;
    // The world runs and its weather can be read: commands may go out (never in the menus, while loading or paused).
    const bool worldRuns = gameRuns && t.hasTruckConfig && (!mem.environment || stats_.gameRainIntensity >= 0.0);
    sim::ClockReading clock;
    if (pc) {
        double now;
        if (scheduleFakePc_) {
            now = *scheduleFakePc_ + (SessionSeconds() - scheduleFakePcSetAt_) / 60.0;
        } else {
            SYSTEMTIME lt;
            GetLocalTime(&lt);
            now = sim::PcClockMinutes(lt.wYear, lt.wMonth, lt.wDay, lt.wHour, lt.wMinute, lt.wSecond, lt.wMilliseconds);
        }
        clock = pcClock_.Step(now, dt, worldRuns);
    } else {
        // (read while the world runs, as the PC's: a jump - the first reading, a load - is then told when a command can follow it)
        clock = gameClock_.Step(t.gameTimeMinutes, static_cast<double>(t.localScale), dt, worldRuns);
    }
    if (clock.valid) {
        if (scheduleSpeed_ != 1.0 && !clock.jumped && scheduleLastClock_ >= 0.0)
            scheduleSpeedOffset_ += (scheduleSpeed_ - 1.0) * std::max(0.0, clock.minutes - scheduleLastClock_);
        scheduleLastClock_ = clock.minutes;
        if (scheduleForceJump_ && worldRuns) {
            clock.jumped = true;
            scheduleForceJump_ = false;
        }
    }
    const double minutes = clock.minutes + scheduleSpeedOffset_;
    const bool enabled = s.enabled && config_.enabled;
    scheduleState_ = enabled && clock.valid ? sim::Evaluate(s, minutes) : sim::ScheduleState{};

    // A weather chosen by hand stands until the schedule's next change; the test harness's own rain (`game_rain`) while it is held.
    bool overrideOn = gameRainHold_ >= 0.0f;
    if (scheduleOverrideUntil_ >= 0.0) {
        if (!enabled || (clock.valid && minutes >= scheduleOverrideUntil_)) {
            scheduleOverrideUntil_ = -1.0;
            if (enabled) LogInfo("Schedule: the schedule drives the weather again ({}: its next change)", sim::MomentText(minutes));
        } else {
            overrideOn = true;
        }
    }
    if (scheduleState_.phase == sim::SchedulePhase::Dry) scheduleHoldMissing_ = false;

    sim::DirectorInput in;
    in.scheduleOn = enabled && !overrideOn && clock.valid;
    in.playerOverride = overrideOn;
    in.multiplayer = InMultiplayer();
    in.console = mem.console;
    in.running = worldRuns;
    in.holdAvailable = mem.rainProfiles && !scheduleHoldMissing_;
    in.jumped = clock.jumped;
    in.jumpMinutes = clock.jumpMinutes;
    in.want = scheduleState_;
    in.outside = s.outside;
    in.gameWeather = stats_.gameWeather;
    in.gameRain = stats_.gameRainIntensity;
    in.dt = dt;
    const sim::DirectorOutput out = weatherDirector_.Step(in);

    auto send = [&](const std::string& command, const char* why) {
        QueueConsoleCommand(command);
        ss.lastCommand = command;
        ++ss.commands;
        LogInfo("Schedule: '{}' - {} ({}{})", command, why ? why : "", sim::MomentText(minutes), pc ? ", the PC's clock" : "");
    };
    if (out.command != sim::WeatherCommand::None)
        send(std::format("g_set_weather {}{}", out.command == sim::WeatherCommand::Bad ? 1 : 0, out.interpolated ? " i" : ""), out.reason);
    if (out.defaultClimate) send("g_set_climate default", out.reason);
    if (clock.jumped && worldRuns && enabled) {
        ++ss.jumps;
        if (clock.jumpMinutes != 0.0)
            LogInfo("Schedule: the clock jumped {:+.0f} min to {} (sleep, a ferry or train, a load): the weather of that moment at once", clock.jumpMinutes,
                    sim::MomentText(minutes));
    }
    if (out.dryGlass && rain_) rain_->AssumeDry();
    if (out.wetGlass && !scheduleWetLogged_) {
        scheduleWetLogged_ = true;
        LogInfo("Schedule: into a rain that was already falling - the glass starts dry and wets as it rains (a glass wet at once is not built yet)");
    }
    scheduleHold_ = out.owns ? static_cast<float>(out.hold) : -1.0f;
    scheduleSnap_ = out.snapHold;
    scheduleHoldRate_ = static_cast<float>(out.holdRate);

    if (enabled && clock.valid && static_cast<int>(scheduleState_.phase) != scheduleLastPhase_) {
        scheduleLastPhase_ = static_cast<int>(scheduleState_.phase);
        if (scheduleState_.slot >= 0)
            LogInfo("Schedule: {} at {} (slot {} {}, peak {:.2f}, rain {} to {})", sim::PhaseName(scheduleState_.phase), sim::MomentText(minutes),
                    scheduleState_.slot + 1, sim::KindName(scheduleState_.kind), scheduleState_.peak, sim::MomentText(scheduleState_.eventStart),
                    sim::MomentText(scheduleState_.eventEnd));
        else
            LogInfo("Schedule: {} at {}", sim::PhaseName(scheduleState_.phase), sim::MomentText(minutes));
    } else if (!enabled) {
        scheduleLastPhase_ = -1;
    }

    ss.enabled = enabled;
    ss.owns = out.owns;
    ss.pcClock = pc;
    ss.slots = static_cast<int>(s.slots.size());
    ss.state = !enabled ? "off" : in.multiplayer ? "suspended: multiplayer" : !mem.console ? "no console" : overrideOn ? "player override"
               : !clock.valid || !worldRuns                                                  ? "waiting for the game"
                                                                                              : "on";
    ss.phase = static_cast<int>(scheduleState_.phase);
    ss.intensity = scheduleState_.intensity;
    ss.slot = scheduleState_.slot;
    ss.minutes = clock.valid ? minutes : -1.0;
    ss.localScale = static_cast<double>(t.localScale);
    ss.weekday = clock.valid ? sim::WeekdayOf(sim::DayOf(minutes)) : -1;
    ss.eventStart = scheduleState_.eventStart;
    ss.eventEnd = scheduleState_.eventEnd;
    ss.overrideUntil = scheduleOverrideUntil_;
    scheduleNextTimer_ += dt;
    if (scheduleNextTimer_ >= 1.0 || clock.jumped) {
        scheduleNextTimer_ = 0.0;
        const auto next = enabled && clock.valid ? sim::NextRain(s, minutes, true) : std::nullopt;
        ss.nextStart = next ? next->start : -1.0;
        ss.nextEarliest = next ? next->earliest : 0.0;
        ss.nextLatest = next ? next->latest : 0.0;
        ss.nextSlot = next ? next->slot : -1;
    }
    return out.owns;
}

void Plugin::OnGameFrameEnd(const game::TelemetrySnapshot&) {
    // The game runs its frames and no Present has reached the plugin: the swap chain it presents is past the hooks.
    if (stats_.frames == 0 && !noPresentLogged_ && ++gameFramesNoPresent_ >= kNoPresentGameFrames) {
        noPresentLogged_ = true;
        LogWarn("No Present has reached the plugin in {} game frames: the picture is presented past its hooks, so no water and no menu "
                "(ALT+R) can be drawn. Usually another layer's swap chain or frame generation (OptiScaler's frame generation, a ReShade "
                "add-on, a DLSS bridge); {}",
                gameFramesNoPresent_, hooks::DescribePresentPath());
    }
    std::vector<std::string> pending;
    {
        std::lock_guard lock(commandMutex_);
        pending.swap(commands_);
    }
    RunDevGameThreadTasks(); // the developer DLL's (src/core/dev_extension.h), before the console commands
    for (const auto& c : pending) {
        if (!gameMemory_.ExecuteCommand(c)) LogWarn("Console command '{}' not executed (console bridge unavailable)", c);
    }
}

// The back buffer before the plugin's UI is drawn, and a text file with the state behind it.
void Plugin::SaveReport() {
    const std::filesystem::path dir = dir_ / L"RealisticRainCaptures" / L"relatos";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    SYSTEMTIME st;
    GetLocalTime(&st);
    std::string truck = lastTelemetry_.truckId[0] ? lastTelemetry_.truckId : "no_truck";
    for (char& ch : truck)
        if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '.' && ch != '_') ch = '_';
    const DebugView view = config_.debugMode ? config_.debugView : DebugView::None;
    const std::string base = std::format("{:04}{:02}{:02}_{:02}{:02}{:02}_{}_{}", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, truck,
                                         ToString(view));
    const std::filesystem::path png = dir / (base + ".png");
    if (!rain_ || !rain_->SaveScreenshot(backBuffer_, png)) {
        LogWarn("Report picture not saved: {}", png.string());
        return;
    }
    const RuntimeStats& s = stats_;
    const game::TelemetrySnapshot& t = lastTelemetry_;
    std::ofstream out(dir / (base + ".txt"));
    out << std::format("RealisticRain {} report {:04}-{:02}-{:02} {:02}:{:02}:{:02}\n", RR_VERSION_STRING, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                       st.wSecond);
    out << std::format("truck: {}\n", t.truckId);
    out << std::format("debug view: {}\n", ToString(view));
    out << std::format("head offset: pos ({:.3f}, {:.3f}, {:.3f}) m, heading {:.1f} deg, pitch {:.1f} deg\n", t.headOffsetPosition.x, t.headOffsetPosition.y,
                       t.headOffsetPosition.z, t.headOffsetOrientation.heading * 360.0, t.headOffsetOrientation.pitch * 360.0);
    out << std::format("game FOV: {:.2f} deg; camera: {} (source {})\n", s.gameFovDeg, s.interiorCamera ? "interior" : "exterior", s.cameraSource);
    out << std::format("camera fix (10 s): live {}, held {}, none {}; past the old limit {}; hold error max {:.1f} mm\n", s.camFixLive, s.camFixHeld,
                       s.camFixNone, s.camFixOverOld, s.camFixHoldErrMax);
    out << std::format("glass: {}\nglass draws: {}\n", s.glassInfo, s.glassDraws);
    out << std::format("depth: {}\ninjection: {}\n", s.depthInfo, s.injection);
    out << std::format("camera vs the game's glass: still {:.1f} mm (max {:.1f}), moving {:.1f} mm (max {:.1f})\n", s.cameraGapRest.meanMm,
                       s.cameraGapRest.maxMm, s.cameraGapMoving.meanMm, s.cameraGapMoving.maxMm);
    out << std::format("wipers: {} | drive {} | {}\ngame blades: {}\n", s.wiperState, s.wiperDrive, s.wiperTrack, s.gameBlades);
    out << std::format("wipers off (since start): {} frames, a blade moving in {}, drops carried in {} of {} GPU readings\n", s.wiperOffFrames,
                       s.wiperOffMoving, s.wiperOffCarried, s.wiperOffReads);
    out << std::format("cabin wear: game {:.3f}{} -> blade damage {:.2f}: streak wear {:.2f}, film {:.1f} + {:.1f} um, tip band {:.0f} mm, "
                       "chatter {:.2f}, pits {:.3f}; set rubber {:.2f}, torn {:.2f}, claw gaps {:.2f}, tip lift {:.0f} mm; strokes {} {} {} {}\n",
                       s.cabinWearGame, s.cabinWearOverride >= 0.0 ? std::format(", override {:.3f}", s.cabinWearOverride) : std::string(),
                       s.bladeDamage, s.bladeStreakWear, s.bladeFilmUm, s.bladeFilmWetUm, s.bladeTipMissM * 1000.0, s.bladeChatter, s.bladePits,
                       s.bladeSetStrength, s.bladeTear, s.bladeClawGap, s.bladeTipLiftM * 1000.0, s.bladeStrokes[0], s.bladeStrokes[1],
                       s.bladeStrokes[2], s.bladeStrokes[3]);
    out << std::format("oncoming traffic: {} read-backs, {} objects, {} tracks, {} coming the other way, {} passes; road water {:.2f} mm; "
                       "at the cab mist {:.2f} g/m3, splash {:.2f} g/m3, gust {:.1f} m/s, sheet {:.0f} um/s{}\n",
                       s.trafficProbes, s.trafficObjects, s.trafficTracks, s.trafficOncoming, s.trafficPasses, s.roadWaterMm, s.sprayMistLwc,
                       s.spraySplashLwc, s.sprayGust, s.sheetFlux,
                       s.trafficPasses ? std::format("; last: a {}{} at {:.0f} km/h on the {}, {:.1f} m away, {:.1f} s ago", s.lastPassKind,
                                                     s.lastPassSynthetic ? " (test)" : "", s.lastPassSpeedKmh, s.lastPassSide < 0 ? "left" : "right",
                                                     s.lastPassGap, s.lastPassAgo)
                                       : std::string());
    out << std::format("rain: {:.2f} ({:.1f} mm/h, {}), cover {:.2f} ({})\n", s.rainIntensity, s.rainRateMmH, s.rainSource, s.coverFactor, s.coverSource);
    out << std::format("drops: {} of {}; fps {:.1f}; GPU {:.3f} ms\n", s.activeDrops, s.dropCapacity, s.fps, s.gpuTotalMs);
    if (!s.lastError.empty()) out << "last error: " << s.lastError << "\n";
    lastReport_ = png;
    LogInfo("Report saved: {} (+ .txt)", png.string());
}

namespace {
// Every swapchain presented through the system's DXGI and the thread that presented it (diagnostics, the log's "Presents"
// line): a driver's frame generation presents through a swapchain and a device of its own, and may present from a thread of its
// own (a player's log of 2026-11-11: the game drawing on one device, NvPresent64.dll presenting on another).
struct PresentSeen {
    IDXGISwapChain* sc = nullptr;
    DWORD thread = 0;
    std::uint64_t count = 0;
    UINT width = 0, height = 0;
    void* device = nullptr;
    unsigned level = 0;
};
PresentSeen g_presents[8];
std::mutex g_presentsMutex;

void NotePresent(IDXGISwapChain* sc) {
    const DWORD thread = GetCurrentThreadId();
    std::lock_guard lock(g_presentsMutex);
    for (PresentSeen& p : g_presents) {
        if (p.sc == sc && p.thread == thread) {
            ++p.count;
            return;
        }
        if (p.sc) continue;
        p.sc = sc;
        p.thread = thread;
        p.count = 1;
        DXGI_SWAP_CHAIN_DESC desc{};
        if (SUCCEEDED(sc->GetDesc(&desc))) {
            p.width = desc.BufferDesc.Width;
            p.height = desc.BufferDesc.Height;
        }
        ID3D11Device* dev = nullptr;
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) && dev) {
            p.device = dev;
            p.level = static_cast<unsigned>(dev->GetFeatureLevel());
            dev->Release();
        }
        return;
    }
}

std::string PresentsReport() {
    std::lock_guard lock(g_presentsMutex);
    std::string text;
    for (PresentSeen& p : g_presents) {
        if (!p.sc) break;
        text += std::format("{}swapchain {} {}x{} of device {} (feature level {:#x}) presented {} times on thread {}", text.empty() ? "" : "; ",
                            static_cast<void*>(p.sc), p.width, p.height, p.device, p.level, p.count, p.thread);
        p.count = 0;
    }
    return text.empty() ? std::string("none") : text;
}
} // namespace

void Plugin::OnPresent(IDXGISwapChain* sc, UINT, UINT) {
    NotePresent(sc);
    if (!active_.load() || deviceFailed_) return;
    const int mode = deviceMode_.load(std::memory_order_acquire);
    if (mode >= kReleased) {
        // The game's frames go through this swap chain from another device, maybe from another thread than the game's: the
        // plugin's frame runs on the game's device (OnGameCopy), nothing of it is touched here.
        if (sc == swapChain_) layerPresents_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!swapChain_) {
        if (!InitDevice(sc)) return;
    }
    if (sc != swapChain_) return;
    if (mode == kHandOverSeen) {
        ReleasePresentingDevice();
        return;
    }
    if (mode == kWatching && ++watchPresents_ > 900) {
        // The game draws elsewhere and no hand-over of its frame was recognised: the plugin stays where it is (the panel works,
        // the water has nothing to go by), with a look at that device's frame for the log.
        // (The watch is let go only once the mode is back to one device. Let go before - as until 2026-11-15 - a hand-over the
        // game's thread recognised in this very present took the mode to kHandOverSeen, the next present released the presenting
        // device, and with no context watched nothing ever adopted the game's: no water and no panel to the session's end. Found
        // by a reading of the code, not seen in a log.)
        int expected = kWatching;
        if (deviceMode_.compare_exchange_strong(expected, kOneDevice, std::memory_order_acq_rel)) {
            hooks::WatchOtherContext(nullptr);
            // Not for good (until 2026-11-15 the look was never made again in the session: a layer that starts handing the frames
            // over later - switched on in the driver's overlay in mid-session, or after a loading screen - left the water off to
            // the end). It is looked for again after a while, longer each time; the frame's 80 lines go to the log once.
            ++otherDeviceRefusals_;
            otherDeviceWait_ = std::min(3600 * otherDeviceRefusals_, 14400);
            if (otherDeviceRefusals_ == 1) {
                LogWarn("The game draws on another device than the one its frames are presented through, and how its frames get there was not "
                        "recognised: the water stays off (the player is told on the screen; it is looked for again in a while). A look at that "
                        "device's frame follows");
                hooks::ProbeOtherContext(watchedContext_, 80);
            } else {
                LogWarn("The game's frames on another device: their hand-over was not recognised again (attempt {}); looked for again after {} presents",
                        otherDeviceRefusals_, otherDeviceWait_);
            }
        }
    }
    RunFrame(sc);
}

void Plugin::RunFrame(IDXGISwapChain* sc) {
    watchdog_.Heartbeat();
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    const double dt = lastPresent_.QuadPart ? static_cast<double>(t0.QuadPart - lastPresent_.QuadPart) / static_cast<double>(qpcFreq_.QuadPart) : 0.0;
    lastPresent_ = t0;

    tracker_.EndFrame();
    stats_.gameDropsHidden = static_cast<int>(tracker_.HiddenDropDraws());
    if (rain_) {
        std::lock_guard lock(steerMutex_);
        if (steerRead_ != steerSent_) {
            rain_->SetSteerSetting(steerKnown_, steerOn_, steerValue_, steerReverse_);
            steerSent_ = steerRead_;
        }
    }
    if (rain_) {
        // The picture as several views side by side (the game's multi-monitor modes): the water goes into each of them.
        SendViewLayout(*rain_, tracker_.Layout());
        tracker_.HideSideViewDrops(tracker_.Layout().Multi() && rain_->SideViewsDrawn());
    }
    // The game's own windshield drops give way to the plugin's water only while the plugin draws it.
    // The panel edits config_ directly while a slider is dragged: the active copy follows every frame.
    RefreshActiveConfig();
    // Not while the plugin cannot draw (no simulation, device removed): the glass would show no drops at all.
    // Nor while the water that should be there has stayed away for seconds (WaterFault: no scene depth, the projection unknown, no
    // picture - a setup the frame's structure is not recognised on): the game's own drops are the player's rain until it is back.
    tracker_.SetGameGlassDrops(rain_ && rain_->Ok() && config_.enabled && waterFaultMonitor_.Reason() == sim::WaterFaultReason::None ? ActiveConfig().gameDrops : GameDrops::Keep);
    ++frameCounts_.frames; // (diagnostics: LogDiagnosticsMinute)
    UpdateHudPath();
    if (!EnsureBackBufferViews(sc)) {
        ++frameCounts_.framesNoBackBuffer;
        return;
    }
    lastTelemetry_ = telemetry_.Latest();
    {
        // The game paused or running again, in the log (a pause hides the water drawn at Present): at most a line every 2 s.
        const int paused = lastTelemetry_.sdkActive && lastTelemetry_.paused ? 1 : 0;
        if (paused != pausedLogged_) {
            LARGE_INTEGER c;
            QueryPerformanceCounter(&c);
            const double now = static_cast<double>(c.QuadPart) / static_cast<double>(qpcFreq_.QuadPart);
            if (now - pauseLineAt_ >= 2.0) {
                if (pausedLogged_ >= 0 || paused) LogInfo("Game {}", paused ? "paused" : "running");
                pausedLogged_ = paused;
                pauseLineAt_ = now;
            }
        }
    }

    // Timing statistics (smoothed).
    const double usualMs = stats_.frameMs;
    ++stats_.frames;
    // What the hooks cost the game's render thread in the frame just ended: its draws and hooked calls counted every frame, the
    // time inside the detours measured on one frame in sixteen.
    {
        const hooks::HookTiming ht = hooks::TakeHookTiming((stats_.frames & 15) == 0);
        stats_.gameDraws = static_cast<int>(ht.draws);
        stats_.hookCalls = static_cast<int>(ht.calls);
        if (ht.measured) {
            stats_.hookMs = stats_.hookMs > 0.0 ? stats_.hookMs * 0.8 + ht.ms * 0.2 : ht.ms;
            stats_.hookClockMs = stats_.hookClockMs > 0.0 ? stats_.hookClockMs * 0.8 + ht.clockMs * 0.2 : ht.clockMs;
        }
    }
    if (dt > 0.0) {
        stats_.frameMs = stats_.frameMs * 0.9 + dt * 1000.0 * 0.1;
        stats_.fps = stats_.frameMs > 0.0 ? 1000.0 / stats_.frameMs : 0.0;
    }
    // Where a layer presents frames of its own between the game's: the rate on the screen, from its presents for a frame of the game's.
    if (deviceMode_.load(std::memory_order_relaxed) == kGameDevice) {
        const std::uint64_t all = layerPresents_.load(std::memory_order_relaxed);
        const double perFrame = static_cast<double>(all - presentsAtFrame_);
        presentsAtFrame_ = all;
        presentsPerFrame_ = presentsPerFrame_ > 0.0 ? presentsPerFrame_ * 0.95 + perFrame * 0.05 : perFrame;
        stats_.presentedFps = stats_.fps * presentsPerFrame_;
    }
    // Is the game drawing on another device? Looked at every 120 presents: another device's immediate context that drew far more
    // than the followed one in that stretch (LookForGameDevice). Until 2026-11-12 only once the followed context had next to no
    // draws (under 8 a frame): a player's log of that day (ReShade + snowymoon + a driver frame layer, RTX 4060 laptop) had about 100
    // draws a frame on the followed context - ReShade's, on the swap chain's device - against 4230 on the game's device, and the
    // plugin never looked: no water for the whole session.
    if (otherDeviceWait_ > 0) --otherDeviceWait_; // (after a hand-over that was not recognised: the next look, later)
    if (deviceMode_.load(std::memory_order_relaxed) == kOneDevice && otherDeviceWait_ == 0) {
        followedDraws_ += static_cast<std::uint64_t>(std::max(stats_.gameDraws, 0));
        // (at once when the game's own shader was seen bound on another device's context: no stretch of presents to count)
        if (++quietFrames_ % 120 == 0 || hooks::GameShaderContext()) {
            LookForGameDevice(followedDraws_);
            followedDraws_ = 0;
        }
    }
    // Game memory probes (cheap reads).
    const auto st = gameMemory_.Status();
    stats_.memoryReport = st.scanned ? st.report : "scanning...";
    stats_.gameRainIntensity = gameMemory_.WeatherRainIntensity().value_or(-1.0f);
    stats_.gameRainAtVehicle = gameMemory_.RainAtVehicle().value_or(-1.0f);
    stats_.gameRoadWetness = gameMemory_.RoadWetness().value_or(-1.0f);
    stats_.gameWeather = gameMemory_.CurrentWeather().value_or(-1);
    stats_.gameCamera = gameMemory_.CameraType().value_or(-1);
    stats_.gameWiperMode = gameMemory_.WiperMode().value_or(-1);
    // The rain schedule (StepSchedule): while it drives the game's weather, the two blocks below take its rain and stand aside.
    scheduleOwns_ = StepSchedule(dt, st);
    RefreshActiveConfig();
    // The game's rain at the plugin's own intensity. The user, 2026-11-10, with the manual source at 1.00 and the game raining
    // at 0.12: "Quando a chuva tá em manual no 1.0 a do game fica 0.12 ou outros valores, n deveria acompanhar o plugin?". With
    // the manual source the intensity on the glass is the player's, so the game's bad weather is given the same one
    // (GameMemory::HoldBadWeatherRain: where the game takes it from, and put back afterwards) - which also makes it rain where
    // the region's climate has none, without changing the climate. It moves to the wanted value over a few seconds, from where
    // the game's rain stood. With the game's weather control on or off - the user, 2026-11-17: "Se eu não ligo o controlar o clima
    // do jogo, e tento mudar a intensidade na fonte da chuva, a Chuva do jogo não acompanha a intensidade": the weather control is
    // the presets' (Clear, Cloudy, Rain...), the manual source drives the game's rain by itself. Never in multiplayer; the test
    // harness's `game_rain` holds a value of its own.
    {
        const Config& ac = ActiveConfig();
        // (with a margin: on at 0.05, off under 0.03 - sim::ManualRainWanted; the block below reads the same)
        manualRainOn_ = ac.rainSource == RainSource::Manual && ac.rainSimulation && sim::ManualRainWanted(manualRainOn_, ac.intensity);
        // (the game's rain is held at the manual intensity whatever it is - 0 too: the Clear and Cloudy presets keep the game dry even
        // where it rolls bad weather itself, 2026-11-17; asking it for bad weather - the block below - only from 0.05)
        const bool manual = ac.enabled && ac.rainSource == RainSource::Manual && ac.rainSimulation;
        // (the rain schedule's rain, when it drives the weather: the shape of its rain of the moment, 0 for its clouds and dry hours)
        const bool bySchedule = gameRainHold_ < 0.0f && scheduleOwns_;
        const float target = gameRainHold_ >= 0.0f ? std::min(gameRainHold_, 1.0f) : (bySchedule ? scheduleHold_ : (manual ? ac.intensity : -1.0f));
        if (target >= 0.0f && !InMultiplayer()) {
            if (stats_.gameRainIntensity >= 0.0f) { // (menus, loading: nothing can be reached, what is held stays)
                const bool paused = lastTelemetry_.sdkActive && lastTelemetry_.paused;
                if (gameRainHeld_ < 0.0f) gameRainHeld_ = std::clamp(static_cast<float>(stats_.gameRainIntensity), 0.0f, 1.0f);
                float step = paused ? 0.0f : (bySchedule ? scheduleHoldRate_ : kGameRainPerSecond) * static_cast<float>(std::clamp(dt, 0.0, 0.25));
                if (bySchedule && scheduleSnap_) step = 1.0f; // after a jump of the schedule's clock: that moment's rain at once
                gameRainHeld_ += std::clamp(target - gameRainHeld_, -step, step);
                const int values = gameMemory_.HoldBadWeatherRain(gameRainHeld_);
                // (the schedule's rain held nowhere for 3 s in a row - a climate whose bad weather has no rain values, not a frame of a
                // load or a region change: it goes on without the hold until its next dry hours)
                if (!bySchedule || values > 0) {
                    scheduleHoldZeroS_ = 0.0;
                } else if (!scheduleHoldMissing_ && !paused && gameMemory_.Status().rainProfiles) {
                    scheduleHoldZeroS_ += std::clamp(dt, 0.0, 0.25);
                    if (scheduleHoldZeroS_ >= 3.0) {
                        scheduleHoldMissing_ = true;
                        LogWarn("Schedule: the game's rain could not be held here (no rain values in this climate's bad weather): bad weather only "
                                "while it rains, and the default climate if it brings none");
                    }
                }
                if (values > 0 && stats_.gameRainProfiles == 0) {
                    const auto own = gameMemory_.HeldBadWeatherRain();
                    stats_.gameRainOwnLo = own.lo;
                    stats_.gameRainOwnHi = own.hi;
                    LogInfo("Weather: the game's rain follows {} ({:.2f}): {} profile values of its bad weather held, their own {:.2f} to {:.2f}",
                            gameRainHold_ >= 0.0f ? "the test harness" : (bySchedule ? "the rain schedule" : "the manual intensity"), target, values, own.lo,
                            own.hi);
                }
                stats_.gameRainProfiles = values;
                stats_.gameRainHold = values > 0 ? gameRainHeld_ : -1.0;
            }
        } else if (gameRainHeld_ >= 0.0f) {
            const int held = stats_.gameRainProfiles;
            const int back = gameMemory_.ReleaseBadWeatherRain();
            if (held > 0) LogInfo("Weather: the game's rain has its own intensity again ({} profile values put back)", back);
            gameRainHeld_ = -1.0f;
            stats_.gameRainProfiles = 0;
            stats_.gameRainHold = -1.0;
        }
    }
    // Rain asked of the game, and checked (sim::WeatherRequest). Wanted by a rainy preset, or by the manual rain source with rain
    // on - the user, 2026-11-10: "quando colocar manual, o plugin precisa fazer a chuva do jogo funcionar também" (the glass had the
    // plugin's water while nothing fell and nothing sounded). A preset only with the game's weather control switched on; the manual
    // source with it on or off (2026-11-17, the block above); never in multiplayer. The game is asked for bad weather; where its rain
    // does not come (a region whose climate has none, in the weather set in use) for the default climate, which rains.
    {
        using WR = sim::WeatherRequest;
        const Config& ac = ActiveConfig();
        // (since 2026-11-17 the presets only set the manual intensity and the sky - ApplyWeatherPreset: no rain of a preset's own here; the
        // old weather control is gone from the panel and its key in the file is not read for this)
        const bool rainyPreset = false;
        const bool manualRain = manualRainOn_; // (the block above's, with its margin)
        // (not while the rain schedule drives the weather: it asks for its own, and fair weather at a rain's end is its call)
        if (scheduleOwns_) weatherByManual_ = false;
        const bool wanted =
            !scheduleOwns_ && ac.enabled && (rainyPreset || manualRain) && stats_.gameRainIntensity >= 0.0f;
        // The manual rain over a preset that is not rain holds the game's weather (sim::ManualWeatherHold: the loop of the game's
        // rain to 0 and back, the sky changing each time, the user 2026-11-17): bad weather the game does not roll away while it
        // wants rain; the factor and the preset's own weather back when it stops. (Its rain unreadable - menus, loading - changes
        // nothing: the hold stands as it was.)
        if (stats_.gameRainIntensity >= 0.0f) {
            const bool holds = sim::ManualWeatherHold::Holds(ac.enabled, manualRain, rainyPreset, scheduleOwns_, InMultiplayer());
            switch (manualWeatherHold_.Step(holds)) {
            case sim::ManualWeatherHold::Change::Take:
                QueueConsoleCommand("uset g_bad_weather_factor 1");
                LogInfo("Weather: the manual rain ({:.2f}) holds the game's weather: bad weather kept (g_bad_weather_factor 1); the game's own chance back when it is off",
                        ac.intensity);
                break;
            case sim::ManualWeatherHold::Change::HandBack:
                if (!InMultiplayer()) {
                    // (the Clear and Cloudy presets just chosen keep fair weather the game does not roll away - ApplyWeatherPreset sent it;
                    // else the game's default chance; the nice weather itself: the request's end below)
                    const bool fairPreset = ac.rainSource == RainSource::Manual && (ac.weatherPreset == WeatherPreset::Clear || ac.weatherPreset == WeatherPreset::Cloudy);
                    QueueConsoleCommand(fairPreset ? "uset g_bad_weather_factor 0" : "uset g_bad_weather_factor 0.07");
                    LogInfo("Weather: the manual rain no longer holds the game's weather{}", fairPreset ? std::format(" (the preset {})", ToString(ac.weatherPreset)) : std::string());
                }
                break;
            default: break;
            }
        }
        if (!wanted && weatherRequest_.GetState() != WR::State::Idle) {
            weatherRequest_.Stop();
            if (weatherByManual_ && ac.enabled && !InMultiplayer()) {
                QueueConsoleCommand("g_set_weather 0");
                LogInfo("Weather: the manual rain is off: nice weather asked of the game again");
            }
            weatherByManual_ = false;
        } else if (wanted && weatherRequest_.GetState() == WR::State::Idle && !InMultiplayer()) {
            weatherRequest_.Start(false);
            LogInfo("Weather: rain is wanted of the game ({}); its own rain is at {:.2f}", rainyPreset ? "the weather preset" : "the manual rain source",
                    stats_.gameRainIntensity);
        }
        // Who wants it now (a preset chosen later takes it over, and the other way round): with the manual source alone, nice
        // weather is asked for again when it is switched off (session 149d: the preset changed meanwhile, and the rain stayed).
        if (wanted && weatherRequest_.GetState() != WR::State::Idle) weatherByManual_ = !rainyPreset;
        const bool paused = lastTelemetry_.sdkActive && lastTelemetry_.paused;
        const WR::Ask ask = weatherRequest_.Step(paused ? 0.0 : dt, stats_.gameRainIntensity, gameMemory_.ClimateId());
        if (ask.climateBack)
            LogInfo("Weather: the game went back to another climate (its rain {:.2f}): the default climate asked again before the rain fades",
                    stats_.gameRainIntensity);
        if (ask.changed) {
            switch (weatherRequest_.GetState()) {
            case WR::State::Raining:
                LogInfo("Weather: the game rains ({:.2f}){}", stats_.gameRainIntensity,
                        weatherRequest_.ViaClimate() ? " in the default climate: the region's own has no rain in this weather set" : "");
                break;
            case WR::State::DefaultClimate:
                LogInfo("Weather: bad weather and the game's rain still at {:.2f} after {:.0f} s: asking for the default climate, which rains",
                        stats_.gameRainIntensity, WR::kWaitS);
                break;
            case WR::State::BadWeather:
                LogInfo("Weather: the game's rain stopped ({:.2f}): asking again", stats_.gameRainIntensity);
                break;
            case WR::State::NoRain:
                LogWarn("Weather: the game does not rain in bad weather, nor in its default climate (its rain at {:.2f}): the plugin cannot make "
                        "the game rain here. The water on the glass follows the plugin's own rain setting",
                        stats_.gameRainIntensity);
                break;
            default: break;
            }
        }
        if (ask.command == WR::Command::BadWeather) QueueConsoleCommand("g_set_weather 1");
        if (ask.command == WR::Command::DefaultClimate) QueueConsoleCommand("g_set_climate default");
        stats_.weatherRequestState = static_cast<int>(weatherRequest_.GetState());
        stats_.weatherRequestViaClimate = weatherRequest_.ViaClimate();
    }

    // Frame diagnostics: the render-pass structure of two frames, once, some seconds after start (troubleshooting).
    if (!config_.frameDiagnostics) frameDiagnosticsDone_ = false;
    else if (!frameDiagnosticsDone_ && stats_.frames > 600) {
        frameDiagnosticsDone_ = true;
        RequestFrameCapture(2);
        LogInfo("Frame diagnostics: writing the render-pass structure of two frames to RealisticRainPlugin.frames.txt");
    }

    PollHotkey();
    cfgPollTimer_ += dt;
    if (cfgPollTimer_ > 1.0) {
        cfgPollTimer_ = 0.0;
        PollConfigFile();
        PollScheduleFile();
    }

    if (rain_ && config_.enabled) {
        hooks::PluginD3DScope scope;
        unsigned long code = 0;
        // The scene depth is captured mid-frame (see onSceneDepthReady): at Present the game may already have
        // discarded its contents, so it is not passed here.
        FrameInputs frame;
        frame.backBuffer = backBuffer_;
        frame.depthReversed = tracker_.SceneDepthReversed();
        if (!GuardedInvoke([&] { rain_->OnPresent(dt, lastTelemetry_, gameMemory_, frame, ActiveConfig(), stats_); }, &code)) {
            // A fault in the rain renderer disables only the rain; the overlay and the game keep running.
            LogError("Exception {:#010x} in the rain renderer; rain disabled for this session", code);
            stats_.lastError = "Rain renderer fault; rain disabled";
            rain_.reset();
        }
    } else if (!rain_) {
        ++frameCounts_.framesNoRain;
    } else {
        ++frameCounts_.framesOff;
    }
    // The water that should be on the glass and is not: since when, why, and the player told.
    UpdateWaterFault(dt);
    // The fog's hint: once a session, when the windshield has fogged up visibly with the air conditioning off.
    if (fogHintLeft_ > 0.0) {
        if (stats_.acOn) fogHintLeft_ = std::min(fogHintLeft_, kFogHintFade); // switched on: it fades at once
        fogHintLeft_ -= dt;
    } else if (!fogHintDone_ && rain_ && config_.enabled && config_.interiorFog && config_.fogHint && !stats_.acOn && stats_.fogMean[0] > 0.3) {
        fogHintDone_ = true;
        fogHintLeft_ = kFogHintSeconds;
        LogInfo("Fog hint shown: the windshield fogs up with the air conditioning off ({})", FormatHotkey(config_.acHotkey));
    }
    // The blower's sound: silent while the game is paused or in the background (the sound has no game audio bus to follow).
    if (airSound_) {
        const bool audible = GetForegroundWindow() == hwnd_ && !(lastTelemetry_.sdkActive && lastTelemetry_.paused);
        airSound_->Update(rain_ && config_.enabled ? rain_->BlowerLevel() : 0.0f, config_.acVolume, audible);
    }
    // RealisticRainDev.dll (developer machines only): looked for once a second during the first minute, once the overlay's
    // ImGui exists (the game loads the plugins folder in its own order).
    if (!DevExtension() && devAttachTries_ < 60 && ++devAttachFrames_ % 120 == 0) {
        ++devAttachTries_;
        TryAttachDevExtension();
    }
    if (reportRequested_ && backBuffer_) {
        reportRequested_ = false;
        hooks::PluginD3DScope scope;
        SaveReport(); // before the UI: the picture shows the game, not the panel
    }
    {
        hooks::PluginD3DScope scope;
        DrawUi();
    }
    // The developer DLL's frame (its head aiming for the harness's look_to), before the harness writes its status.
    RunDevFrame(dt);
    // After the UI: the harness's screenshots show what the player sees (overlays included).
    const bool harnessBySwitch = harnessSwitch_ && DevExtension() != nullptr;
    if (harnessBySwitch && !config_.testHarness && !harnessSwitchLogged_) {
        harnessSwitchLogged_ = true;
        LogInfo("Test harness on for this session: RealisticRainPlugin.harness is present and the developer DLL is attached (the setting Debug.TestHarness is off)");
    }
    if (config_.testHarness || harnessBySwitch) {
        hooks::PluginD3DScope scope;
        harness_.Poll(dt, *this, rain_.get(), backBuffer_);
    }
    ReleaseFrameReferences();
    LARGE_INTEGER t1;
    QueryPerformanceCounter(&t1);
    const double cpuMs = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(qpcFreq_.QuadPart);
    stats_.cpuPluginMs = stats_.cpuPluginMs * 0.95 + cpuMs * 0.05;
    ReportHitch(dt * 1000.0, usualMs, cpuMs);
    ReportPerformance(dt);
    RecordFrame(dt);
    presentCallQpc_ = static_cast<std::uint64_t>(t1.QuadPart); // (AfterPresent: the wait inside the real Present from here)
}

// Right after the real Present returned (the game's thread): how long it held the game. A long wait there each frame is the GPU
// (or v-sync, or a frame limiter in the driver) setting the pace; a short one leaves the CPU's work as the frame's length.
void Plugin::AfterPresent(IDXGISwapChain* sc) {
    if (!presentCallQpc_ || sc != swapChain_) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const double ms = static_cast<double>(static_cast<std::uint64_t>(now.QuadPart) - presentCallQpc_) * 1000.0 / static_cast<double>(qpcFreq_.QuadPart);
    presentCallQpc_ = 0;
    if (ms >= 0.0 && ms < 1000.0) {
        frameTimes_.presentWaitMs += ms;
        ++frameTimes_.presentWaits;
        if (FlightRecord* r = recorder_.Last()) r->presentWaitMs = static_cast<float>(ms);
    }
}

// Video memory every 2 s, and a performance line in the log every minute while the water is drawn: what a player's log
// needs to tell the plugin's cost from the game's. A tester's GTX 1650 (4 GB, the game at 2056x1536) lost 16 fps in a storm
// with the wipers on after Quality went from High to Ultra; the plugin's own GPU time cannot explain it (2026-11-04).
void Plugin::ReportPerformance(double dt) {
    perfTimer_ += dt;
    vramTimer_ += dt;
    if (adapter3_ && vramTimer_ >= 2.0) {
        vramTimer_ = 0.0;
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (SUCCEEDED(adapter3_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) && info.Budget > 0) {
            stats_.vramUsageMb = static_cast<double>(info.CurrentUsage) / 1048576.0;
            stats_.vramBudgetMb = static_cast<double>(info.Budget) / 1048576.0;
            vramPeakMb_ = std::max(vramPeakMb_, stats_.vramUsageMb);
            // Over its budget the OS moves the process's allocations to system memory: frames stall while they come back.
            const bool over = info.CurrentUsage > info.Budget;
            if (over != vramOver_ && (over || stats_.vramUsageMb < 0.95 * stats_.vramBudgetMb)) {
                vramOver_ = over;
                if (over)
                    LogWarn("Video memory over budget: the game uses {:.0f} MB of the {:.0f} MB Windows gives it (quality {}); textures move to "
                            "system memory and frames stall. A lower Quality, or the game's own texture and scaling settings, help",
                            stats_.vramUsageMb, stats_.vramBudgetMb, ToString(ActiveConfig().quality));
                else
                    LogInfo("Video memory back within budget: {:.0f} of {:.0f} MB", stats_.vramUsageMb, stats_.vramBudgetMb);
            }
        }
    }
    // The power source every 10 s, in the log when it changes (a laptop unplugged or put on battery saver runs its GPU and CPU
    // slower: a frame rate falling for no reason of the game's or the plugin's). A desktop on mains says nothing.
    powerTimer_ += dt;
    if (powerTimer_ >= 10.0) {
        powerTimer_ = 0.0;
        SYSTEM_POWER_STATUS ps{};
        if (GetSystemPowerStatus(&ps) && ps.ACLineStatus != 255) {
            const int power = (ps.ACLineStatus == 1 ? 0 : 1) + ((ps.SystemStatusFlag & 1) ? 2 : 0);
            if (power != powerLogged_) {
                if (powerLogged_ >= 0 || power != 0)
                    LogInfo("Power: {}{}", (power & 1) ? "on battery" : "on mains", (power & 2) ? ", battery saver on (the machine runs slower)" : "");
                powerLogged_ = power;
            }
        }
    }
    // How fast the game's mapped constants read, once, as soon as a megabyte of them has been timed: write-combined memory read
    // at a few hundred MB/s on the AMD PCs of 2026-11-11 against 12-13 GB/s on the NVIDIA one here, and the per-minute line came
    // too late for players whose frame rate fell (three logs of 2026-11-12 ended 5 to 18 s after the plugin loaded).
    if (!constantsRateLogged_) {
        const std::uint64_t bytes = sim::g_uploadTimedBytes.load(std::memory_order_relaxed), ns = sim::g_uploadTimedNs.load(std::memory_order_relaxed);
        if (bytes >= (1u << 20) && ns > 0) {
            constantsRateLogged_ = true;
            const double rate = static_cast<double>(bytes) / 1048576.0 / (static_cast<double>(ns) * 1e-9);
            LogInfo("Constants: the first {:.0f} KB of the game's mapped constants read in {:.2f} ms ({:.0f} MB/s)", static_cast<double>(bytes) / 1024.0,
                    static_cast<double>(ns) * 1e-6, rate);
            // Slow memory (a player's RX 6700 XT and Ryzen 5 1600X: 15 MB/s, 3 to 15 ms a frame and a ~66 ms frame at each scan,
            // 2026-11-12): from here the game writes its constants into a shadow the plugin reads (hooks::SetConstantShadow).
            if (shadowForced_ == 0 && rate < kShadowBelowMBps) {
                hooks::SetConstantShadow(true);
                LogInfo("Constants shadow on: the game's mapped constants read at {:.0f} MB/s (under {:.0f}); from here the game writes them into a copy "
                        "in ordinary memory that the plugin reads, and the pages it wrote go to its buffer at each Unmap",
                        rate, kShadowBelowMBps);
            }
        }
    }
    // The first line after 20 s, the next ones every minute; also with no water drawn yet (menus, outside cameras: "water drawn:
    // n/a"), where a player whose frame rate fell may stay the whole session.
    if (perfTimer_ < (perfLines_ == 0 ? 20.0 : 60.0)) return;
    perfTimer_ = 0.0;
    LogDiagnosticsMinute(); // (also with the plugin switched off: why no water is exactly what such a log must tell)
    if (!rain_ || !config_.enabled) return;
    ++perfLines_;
    // How fast the game's mapped constants read: the copies of 16 KB and over since the last line (simulation/upload_reader.h).
    std::string constantsRate;
    {
        const std::uint64_t bytes = sim::g_uploadTimedBytes.exchange(0), ns = sim::g_uploadTimedNs.exchange(0);
        if (bytes >= (1u << 20) && ns > 0) constantsRate = std::format(", copied at {:.0f} MB/s", static_cast<double>(bytes) / 1048576.0 / (static_cast<double>(ns) * 1e-9));
        // With the shadow: what its copies to the game's buffers cost, a frame.
        const hooks::ShadowStats sh = hooks::TakeShadowStats();
        const double frames = static_cast<double>(std::max<std::uint64_t>(stats_.frames - perfFramesAt_, 1));
        if (sh.maps > 0)
            constantsRate += std::format("; shadow: {:.1f} maps, {:.0f} KB copied to the game's buffers in {:.3f} ms a frame{}", static_cast<double>(sh.maps) / frames,
                                         static_cast<double>(sh.bytes) / 1024.0 / frames, static_cast<double>(sh.ns) * 1e-6 / frames,
                                         sh.fullCopies ? std::format(", {} whole", sh.fullCopies) : std::string());
        else if (sh.broken)
            constantsRate += "; shadow: off (an Unmap was not seen)";
        perfFramesAt_ = stats_.frames;
    }
    LogInfo("Performance: {:.0f} fps{}; plugin GPU {:.2f} ms (simulation {:.2f}, composite {:.2f}), CPU {:.2f} ms (peak {:.2f}), {} drops, quality {}, "
            "scene {}; in the game's frame: {} draws, {} hooked calls, at most {:.2f} ms in the hooks (about {:.2f} of it the clock's own), {} glass "
            "draws replayed ({:.3f} ms), {} of the world's left out, the game's constants read in {:.3f} ms ({:.0f} KB of them a frame{}); water drawn: "
            "{}{}{}",
            stats_.fps, stats_.presentedFps > 0.0 ? std::format(" ({:.0f} on the screen, with the frames a layer adds)", stats_.presentedFps) : std::string(),
            stats_.gpuTotalMs, stats_.gpuSimMs, stats_.gpuCompositeMs, stats_.cpuPluginMs, stats_.cpuPluginPeakMs, stats_.activeDrops,
            ToString(ActiveConfig().quality), stats_.depthInfo, stats_.gameDraws, stats_.hookCalls, stats_.hookMs, stats_.hookClockMs, stats_.glassDraws,
            stats_.glassReplayMs, stats_.glassDrawsSkipped, stats_.constantsMs, stats_.constantsKb, constantsRate, stats_.injection,
            stats_.dryIdle ? "; dry glass: at rest" : "",
            stats_.vramBudgetMb > 0.0 ? std::format("; video memory {:.0f} MB (peak {:.0f}) of {:.0f} MB", stats_.vramUsageMb, vramPeakMb_, stats_.vramBudgetMb)
                                      : std::string());
    vramPeakMb_ = stats_.vramUsageMb;
    LogInfo("Graphics calls {}", hooks::ContextReport());
    LogInfo("Game shaders: {}", hooks::ShaderReport());
    LogInfo("Constants reading {}", rain_->ConstantsReport());
    {
        const std::uint64_t all = layerPresents_.load(std::memory_order_relaxed);
        const std::uint64_t presents = all - presentsAtReport_;
        presentsAtReport_ = all;
        LogInfo("Presents since the last report: {}{}", PresentsReport(),
                deviceMode_.load(std::memory_order_relaxed) == kGameDevice
                    ? std::format("; the game's frames are presented through another device: {} frames of the game's, {} presents", gameFrames_, presents)
                    : std::string());
        gameFrames_ = 0;
    }
}

// Every minute (with the performance line): what became of the water in each frame and why, the frame's structure as the tracker
// saw it, the plugin's own frames without the water's work, and the settings changed since the last such line. Plain counts kept
// as the frames go (a few integer additions a frame); the text is made here, once a minute.
void Plugin::LogDiagnosticsMinute() {
    LogInfo("Frame times {}", FrameTimesText(frameTimes_));
    frameTimesTotal_.Add(frameTimes_);
    frameTimes_ = FrameTimes{};
    LogInfo("System: {}", SystemText());
    if (rain_) LogInfo("Water {}", rain_->TakeWaterReport());
    LogInfo("Frame structure {}", tracker_.RenderReport());
    LogInfo("Plugin frames {}", PluginFramesText(false));
    frameTotals_.Add(frameCounts_);
    frameCounts_ = FrameCounts{};
    const auto changed = ConfigDifferences(loggedConfig_, config_, true);
    if (!changed.empty()) {
        LogInfo("Settings changed since the last such line: {}", JoinList(changed));
        loggedConfig_ = config_;
    }
}

void Plugin::FrameTimes::Add(const FrameTimes& o) {
    for (std::size_t i = 0; i < hist.size(); ++i) hist[i] += o.hist[i];
    frames += o.frames;
    over33 += o.over33;
    over50 += o.over50;
    over100 += o.over100;
    presentWaits += o.presentWaits;
    sumMs += o.sumMs;
    maxMs = std::max(maxMs, o.maxMs);
    pluginMs += o.pluginMs;
    pluginMaxMs = std::max(pluginMaxMs, o.pluginMaxMs);
    gpuMs += o.gpuMs;
    presentWaitMs += o.presentWaitMs;
}

std::string Plugin::FrameTimesText(const FrameTimes& f) {
    if (f.frames == 0) return "in 0 frames";
    // The 1 % slowest frames start where the histogram's top 1 % begins.
    const std::uint64_t top = std::max<std::uint64_t>(1, f.frames / 100);
    std::uint64_t seen = 0;
    double p99 = f.maxMs;
    for (std::size_t i = f.hist.size(); i-- > 0;) {
        seen += f.hist[i];
        if (seen >= top) {
            p99 = static_cast<double>(i) * 0.5;
            break;
        }
    }
    const double n = static_cast<double>(f.frames);
    const double avg = f.sumMs / n;
    const double wait = f.presentWaits ? f.presentWaitMs / static_cast<double>(f.presentWaits) : 0.0;
    return std::format("in {} frames: average {:.1f} ms ({:.0f} fps), the 1 % slowest from {:.1f} ms, the worst {:.1f} ms; over 33 ms {}, over 50 ms {}, "
                       "over 100 ms {}; the plugin a frame: CPU {:.2f} ms (at most {:.2f}), GPU {:.2f} ms; the game's thread waited in Present {:.1f} ms a "
                       "frame ({:.0f} % of it: {})",
                       f.frames, avg, avg > 0.0 ? 1000.0 / avg : 0.0, p99, f.maxMs, f.over33, f.over50, f.over100, f.pluginMs / n, f.pluginMaxMs, f.gpuMs / n,
                       wait, avg > 0.0 ? 100.0 * wait / avg : 0.0,
                       avg > 0.0 && wait > 0.5 * avg ? "the GPU, v-sync or a frame limiter sets the pace" : "the CPU's work sets the pace");
}

std::string Plugin::SystemText() {
    std::string s;
    // The process's CPU time against the clock since the last line, as a share of the whole machine and in cores.
    FILETIME created, exited, kernel, user;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        const auto t100 = [](const FILETIME& ft) { return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime; };
        const std::uint64_t cpu = t100(kernel) + t100(user);
        const std::uint64_t wall = static_cast<std::uint64_t>(now.QuadPart);
        if (cpuWallAt_ && wall > cpuWallAt_) {
            const double seconds = static_cast<double>(wall - cpuWallAt_) / static_cast<double>(qpcFreq_.QuadPart);
            const double cores = static_cast<double>(cpu - cpuTimeAt_) * 1e-7 / seconds;
            SYSTEM_INFO si{};
            GetSystemInfo(&si);
            s += std::format("game process CPU {:.1f} cores' worth ({:.0f} % of the {} logical processors)", cores,
                             100.0 * cores / std::max<DWORD>(1, si.dwNumberOfProcessors), si.dwNumberOfProcessors);
        } else {
            s += "game process CPU: from the next line on";
        }
        cpuTimeAt_ = cpu;
        cpuWallAt_ = wall;
    }
    PROCESS_MEMORY_COUNTERS_EX pm{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm)))
        s += std::format("; its memory: working set {:.0f} MB, committed {:.0f} MB", static_cast<double>(pm.WorkingSetSize) / 1048576.0,
                         static_cast<double>(pm.PrivateUsage) / 1048576.0);
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms))
        s += std::format("; the machine's memory free {:.0f} of {:.0f} MB", static_cast<double>(ms.ullAvailPhys) / 1048576.0,
                         static_cast<double>(ms.ullTotalPhys) / 1048576.0);
    SYSTEM_POWER_STATUS ps{};
    if (GetSystemPowerStatus(&ps) && ps.ACLineStatus != 255)
        s += std::format("; power: {}{}", ps.ACLineStatus == 1 ? "mains" : "battery", (ps.SystemStatusFlag & 1) ? ", battery saver on" : "");
    return s;
}

double Plugin::SessionSeconds() const {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return sessionStartQpc_ && qpcFreq_.QuadPart
               ? static_cast<double>(static_cast<std::uint64_t>(now.QuadPart) - sessionStartQpc_) / static_cast<double>(qpcFreq_.QuadPart)
               : 0.0;
}

std::string Plugin::SessionStamp() const {
    SYSTEMTIME st;
    GetLocalTime(&st);
    return std::format("{:04}{:02}{:02}_{:02}{:02}{:02}", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
}

// Every frame (the end of RunFrame): its record - a few dozen bytes into the recorder's ring - and what it shows wrong, if anything.
void Plugin::RecordFrame(double dt) {
    const double t = SessionSeconds();
    const gfx::FrameTracker::FrameSummary& f = tracker_.LastFrameSummary();
    FlightRecord r;
    r.t = static_cast<float>(t);
    r.frameMs = static_cast<float>(dt * 1000.0);
    r.pluginMs = static_cast<float>(lastPluginMs_);
    r.gpuMs = rain_ && config_.enabled ? static_cast<float>(stats_.gpuTotalMs) : 0.0f;
    r.fovDeg = static_cast<float>(stats_.gameFovDeg);
    r.frame = static_cast<std::uint32_t>(stats_.frames);
    r.depthW = f.depthW;
    r.depthH = f.depthH;
    r.gameDraws = static_cast<std::uint16_t>(std::clamp(stats_.gameDraws, 0, 65535));
    r.water = rain_ && config_.enabled ? static_cast<std::uint8_t>(rain_->LastWaterOutcome()) : 0;
    r.waterPoint = f.waterPoint;
    r.readyBy = f.readyBy;
    r.drops = f.drops;
    r.uiDraws = f.uiDraws;
    r.bbFullscreen = f.bbFullscreen;
    r.flags = static_cast<std::uint8_t>((f.depthSwitched ? FlightRecord::kDepthSwitched : 0) | (f.depthLost ? FlightRecord::kDepthLost : 0) |
                                        (f.depthStable ? FlightRecord::kDepthStable : 0) | (f.copiedAfterReady ? FlightRecord::kCopied : 0) |
                                        (f.clearedAfterReady ? FlightRecord::kCleared : 0) |
                                        (lastTelemetry_.sdkActive && lastTelemetry_.paused ? FlightRecord::kPaused : 0) |
                                        (stats_.interiorCamera ? FlightRecord::kInterior : 0) |
                                        (RainSystem::WaterOutcomeIsFault(r.water) ? FlightRecord::kWaterFault : 0));
    const FlightRecorder::Anomaly a = recorder_.Push(r);
    const int kind = static_cast<int>(a);
    if (a != FlightRecorder::Anomaly::None && kind < static_cast<int>(std::size(anomalyAt_)) && t - anomalyAt_[kind] >= 600.0 &&
        recordingsThisSession_ < 8 && !pendingRecording_.active) {
        anomalyAt_[kind] = t;
        ++recordingsThisSession_;
        const std::string name = SessionStamp() + "_" + FlightRecorder::AnomalyName(a);
        std::error_code ec;
        std::filesystem::create_directories(DiagnosticsDir(), ec);
        // The frame structure of the next frames, right after the anomaly (not while another capture runs - the test harness's).
        const bool capture = !tracker_.Capturing();
        if (capture) tracker_.RequestCapture(2, DiagnosticsDir() / (name + "_frames.txt"));
        pendingRecording_ = PendingRecording{true, t + 2.0, name, FlightRecorder::AnomalyName(a)};
        LogInfo("Diagnostics: {} at {:.1f} s: the last 20 s are recorded to RealisticRainDiagnostics\\{}.txt{}", FlightRecorder::AnomalyName(a), t, name,
                capture ? std::format(", the frame structure to {}_frames.txt", name) : std::string());
    }
    if (pendingRecording_.active && t >= pendingRecording_.dueAt) {
        pendingRecording_.active = false;
        WriteRecording(pendingRecording_.name, pendingRecording_.reason);
    }
}

// The last 22 s of records to RealisticRainDiagnostics\<name>.txt, formatted and written on a thread of its own (the game's frame
// only copies the records); the folder keeps its newest 40 files.
void Plugin::WriteRecording(const std::string& name, const std::string& reason) {
    if (recordingThread_.joinable()) recordingThread_.join(); // (the last one: long done by now)
    std::vector<FlightRecord> records = recorder_.Recent(22.0);
    const std::filesystem::path dir = DiagnosticsDir();
    std::string header = std::format("RealisticRain flight recording: {} ({} frames, the last {:.1f} s)\nBuild: {}\n", reason, records.size(),
                                     records.empty() ? 0.0 : static_cast<double>(records.back().t - records.front().t), buildLine_);
    recordingThread_ = std::thread([dir, name, header = std::move(header), records = std::move(records)] {
        GuardedInvoke([&] {
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            {
                std::ofstream out(dir / (name + ".txt"), std::ios::binary | std::ios::trunc);
                out << header << FlightRecorder::Format(records, &RainSystem::WaterOutcomeName);
            }
            // The newest 40 of the plugin's own files there (recordings, their frame captures, packs) are kept.
            std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
            for (const auto& e : std::filesystem::directory_iterator(dir, ec))
                if (e.is_regular_file(ec)) files.emplace_back(e.last_write_time(ec), e.path());
            if (files.size() > 40) {
                std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                for (std::size_t i = 40; i < files.size(); ++i) std::filesystem::remove(files[i].second, ec);
            }
        });
    });
}

std::vector<Plugin::SelfCheck> Plugin::SelfChecks() const {
    std::vector<SelfCheck> out;
    auto add = [&](int level, const char* namePt, const char* nameEn, std::string detailPt, std::string detailEn) {
        out.push_back(SelfCheck{level, namePt, nameEn, std::move(detailPt), std::move(detailEn)});
    };
    const gfx::FrameTracker::FrameSummary& f = tracker_.LastFrameSummary();
    // The game's frames.
    if (!swapChain_) add(2, "Quadros do jogo", "Game frames", "nenhum visto ainda (só DirectX 11)", "none seen yet (DirectX 11 only)");
    else {
        const int mode = deviceMode_.load(std::memory_order_relaxed);
        add(0, "Quadros do jogo", "Game frames",
            std::format("{}x{}{}", bbWidth_, bbHeight_, mode == kGameDevice ? ", pelo dispositivo do jogo (camada de frames do driver)" : ""),
            std::format("{}x{}{}", bbWidth_, bbHeight_, mode == kGameDevice ? ", through the game's device (a driver frame layer)" : ""));
    }
    // Truck and camera.
    if (!lastTelemetry_.hasTruckConfig) add(1, "Caminhão", "Truck", "nenhum carregado: sem caminhão não há água", "none loaded: no water without a truck");
    else add(0, "Caminhão", "Truck", lastTelemetry_.truckId, lastTelemetry_.truckId);
    add(stats_.interiorCamera ? 0 : 3, "Câmera", "Camera", stats_.interiorCamera ? "interna" : "fora da cabine: água só na câmera interna",
        stats_.interiorCamera ? "interior" : "outside the cabin: water in the interior camera only");
    // Depth, projection, water.
    if (tracker_.HasSceneDepth()) add(0, "Profundidade da cena", "Scene depth", std::format("{}x{}", f.depthW, f.depthH), std::format("{}x{}", f.depthW, f.depthH));
    else add(1, "Profundidade da cena", "Scene depth", "não encontrada (menus, carregamento; senão veja o log)", "not found (menus, loading; otherwise see the log)");
    const bool projectionUnknown = stats_.depthInfo.find("projection unknown") != std::string::npos;
    add(projectionUnknown ? 2 : 0, "Projeção da câmera", "Camera projection", projectionUnknown ? "desconhecida: a água não é desenhada" : stats_.depthInfo,
        projectionUnknown ? "unknown: the water is not drawn" : stats_.depthInfo);
    if (!rain_ || !config_.enabled) {
        add(2, "Água", "Water", !rain_ ? "sem sistema de chuva (falha: veja o log)" : "o mod está desligado", !rain_ ? "no rain system (a fault: see the log)" : "the mod is off");
    } else {
        const int w = rain_->LastWaterOutcome();
        const bool drawn = w == 1 || w == 2;
        add(drawn ? 0 : (RainSystem::WaterOutcomeIsFault(w) ? 2 : 3), "Água", "Water", RainSystem::WaterOutcomeName(w), RainSystem::WaterOutcomeName(w));
    }
    static const char* const kPointPt[] = {"no Present (por cima da HUD)", "no passe final separado", "antes do primeiro desenho da HUD"};
    static const char* const kPointEn[] = {"at Present (over the HUD)", "at the separate final pass", "before the HUD's first draw"};
    add(f.waterPoint == 0 ? 1 : 0, "Ponto da água", "Water's point", kPointPt[std::min<int>(f.waterPoint, 2)], kPointEn[std::min<int>(f.waterPoint, 2)]);
    static const char* const kDropsPt[] = {"escondidas", "mantidas pela opção", "mantidas em outra vista", "o shader delas em outra profundidade", "não vistas"};
    static const char* const kDropsEn[] = {"hidden", "kept by the setting", "kept in another view", "their shader on another depth", "not seen"};
    add(f.drops == 3 ? 2 : (f.drops == 0 || f.drops == 4 ? 0 : 3), "Gotas do jogo", "Game's raindrops", kDropsPt[std::min<int>(f.drops, 4)],
        kDropsEn[std::min<int>(f.drops, 4)]);
    // Other graphics layers.
    std::string layersPt, layersEn;
    if (reshadeLogged_) {
        layersPt += "ReShade (os efeitos dele desenham por cima da água; o add-on de profundidade pode copiar o depth)";
        layersEn += "ReShade (its effects draw over the water; its depth add-on may copy the depth)";
    }
    if (dxgiProxy_) {
        layersPt += std::string(layersPt.empty() ? "" : "; ") + "dxgi.dll na pasta do jogo (snowymoon ou outro proxy)";
        layersEn += std::string(layersEn.empty() ? "" : "; ") + "a dxgi.dll in the game's folder (snowymoon or another proxy)";
    }
    if (f.bbFullscreen > 1 && f.uiDraws > 0) {
        layersPt += std::string(layersPt.empty() ? "" : "; ") + std::format("{} desenhos de tela cheia no back buffer neste quadro", f.bbFullscreen);
        layersEn += std::string(layersEn.empty() ? "" : "; ") + std::format("{} full-screen draws into the back buffer this frame", f.bbFullscreen);
    }
    add(reshadeLogged_ ? 1 : 3, "Outras camadas gráficas", "Other graphics layers", layersPt.empty() ? "nenhuma" : layersPt, layersEn.empty() ? "none" : layersEn);
    if (InMultiplayer())
        add(3, "Multiplayer", "Multiplayer", "carregado: o controle do clima do jogo (e a agenda de chuva) fica desligado",
            "loaded: the game's weather control (and the rain schedule) stays off");
    // Cost and memory.
    const bool heavy = stats_.gpuTotalMs > 3.0 || (stats_.fps > 0.0 && stats_.fps < 30.0);
    add(heavy ? 1 : 0, "Desempenho", "Performance",
        std::format("{:.0f} fps; mod: GPU {:.2f} ms, CPU {:.2f} ms", stats_.fps, stats_.gpuTotalMs, stats_.cpuPluginMs),
        std::format("{:.0f} fps; mod: GPU {:.2f} ms, CPU {:.2f} ms", stats_.fps, stats_.gpuTotalMs, stats_.cpuPluginMs));
    if (stats_.vramBudgetMb > 0.0)
        add(vramOver_ ? 2 : 0, "Memória de vídeo", "Video memory", std::format("{:.0f} de {:.0f} MB", stats_.vramUsageMb, stats_.vramBudgetMb),
            std::format("{:.0f} of {:.0f} MB", stats_.vramUsageMb, stats_.vramBudgetMb));
    if (!stats_.lastError.empty()) add(2, "Último erro", "Last error", stats_.lastError, stats_.lastError);
    return out;
}

std::string Plugin::MakeDiagnosticPack() {
    const std::filesystem::path dir = DiagnosticsDir();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (recordingThread_.joinable()) recordingThread_.join();
    std::vector<ZipEntry> files;
    std::size_t bytes = 0;
    auto addFile = [&](const std::filesystem::path& p, const std::string& name) {
        std::ifstream in(p, std::ios::binary);
        if (!in) return;
        std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (data.size() > (16u << 20)) data.resize(16u << 20);
        bytes += data.size();
        files.push_back({name, Log::Sanitize(data)});
    };
    // The self-check and the last 20 s, as they are now.
    std::string check = "RealisticRain self-check\nBuild: " + buildLine_ + "\n";
    static const char* const kLevels[] = {"ok", "WARN", "FAULT", "info"};
    for (const SelfCheck& c : SelfChecks()) check += std::format("{:5} {}: {}\n", kLevels[std::clamp(c.level, 0, 3)], c.nameEn, c.detailEn);
    files.push_back({"selfcheck.txt", check});
    const std::vector<FlightRecord> recent = recorder_.Recent(22.0);
    files.push_back({"recording_now.txt", std::format("RealisticRain flight recording: asked for by the player ({} frames)\nBuild: {}\n", recent.size(), buildLine_) +
                                              FlightRecorder::Format(recent, &RainSystem::WaterOutcomeName)});
    files.push_back({"README.txt", "RealisticRain diagnostic pack: the plugin's log (and the previous session's), its settings, the self-check, the last 20 s "
                                   "frame by frame (recording_now.txt), the frame structure capture, and this session's automatic recordings with their "
                                   "frame captures. No screenshots; the Windows user folder is written as %USERPROFILE%.\n"});
    addFile(Log::Path(), "RealisticRainPlugin.log");
    {
        std::filesystem::path old = Log::Path();
        old += L".old";
        addFile(old, "RealisticRainPlugin.log.old");
    }
    addFile(cfgPath_, "RealisticRainPlugin.cfg");
    addFile(dir_ / L"RealisticRainPlugin.frames.txt", "RealisticRainPlugin.frames.txt");
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        if (!e.is_regular_file(ec) || e.path().extension() != L".txt" || e.last_write_time(ec) < sessionStartFile_) continue;
        addFile(e.path(), "recordings/" + e.path().filename().string());
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    const auto dosTime = static_cast<std::uint16_t>((st.wHour << 11) | (st.wMinute << 5) | (st.wSecond / 2));
    const auto dosDate = static_cast<std::uint16_t>(((st.wYear - 1980) << 9) | (st.wMonth << 5) | st.wDay);
    const std::string zip = BuildZip(files, dosTime, dosDate);
    const std::filesystem::path out = dir / ("RealisticRain_diagnostico_" + SessionStamp() + ".zip");
    {
        std::ofstream f(out, std::ios::binary | std::ios::trunc);
        f.write(zip.data(), static_cast<std::streamsize>(zip.size()));
        if (!f) {
            LogWarn("Diagnostic pack not written: {}", out.string());
            return "erro / error: " + out.string();
        }
    }
    lastPackPath_ = out.string();
    LogInfo("Diagnostic pack written: {} ({} files, {:.0f} KB)", lastPackPath_, files.size(), static_cast<double>(zip.size()) / 1024.0);
    for (const SelfCheck& c : SelfChecks()) LogInfo("Self-check {}: {}: {}", kLevels[std::clamp(c.level, 0, 3)], c.nameEn, c.detailEn);
    return lastPackPath_;
}

std::string Plugin::PluginFramesText(bool session) const {
    FrameCounts c = frameCounts_;
    if (session) c.Add(frameTotals_);
    std::string s = std::format("in {} frames:", c.frames);
    const std::uint64_t skipped = c.framesOff + c.framesNoRain + c.framesNoBackBuffer;
    if (skipped == 0) return s + " the water's work in all";
    s += std::format(" the water's work in {}, not in {} (", c.frames - std::min(c.frames, skipped), skipped);
    std::string why;
    if (c.framesOff) why += std::format("plugin switched off {}", c.framesOff);
    if (c.framesNoRain) why += std::format("{}no rain system (a fault or no device) {}", why.empty() ? "" : ", ", c.framesNoRain);
    if (c.framesNoBackBuffer) why += std::format("{}the back buffer not available {}", why.empty() ? "" : ", ", c.framesNoBackBuffer);
    return s + why + ")";
}

// A frame far longer than usual (a stutter), or one the plugin itself spent long on, goes to the log with what the plugin
// did in it - at most one line per 10 s: a stutter the plugin takes no part in shows a small share of its own.
void Plugin::ReportHitch(double frameMs, double usualMs, double presentCpuMs) {
    // The before-HUD composite ran inside the game's frame, outside the Present work timed here.
    double beforeHudMs = 0.0;
    std::string parts = rain_ ? rain_->TakeCpuSections(&beforeHudMs) : std::string();
    // And the reading of the game's constants, inside its own Unmap: on AMD's write-combined memory the part that cost the most
    // (2026-11-11), and until 2026-11-12 not counted here, so a slow read never showed as a slow frame.
    const double constantsMs = rain_ && config_.enabled ? stats_.constantsFrameMs : 0.0;
    if (constantsMs >= 0.05) parts += std::format("{}reading the game's mapped constants {:.2f}", parts.empty() ? "" : ", ", constantsMs);
    const double pluginMs = presentCpuMs + beforeHudMs + constantsMs;
    lastPluginMs_ = pluginMs; // (the flight recorder's record: RecordFrame)
    if (frameMs > 0.0 && frameMs < 1000.0) { // (diagnostics: FrameTimesText; loading screens' long frames left out)
        FrameTimes& f = frameTimes_;
        ++f.frames;
        f.sumMs += frameMs;
        f.maxMs = std::max(f.maxMs, frameMs);
        ++f.hist[std::min<std::size_t>(static_cast<std::size_t>(frameMs * 2.0), f.hist.size() - 1)];
        f.over33 += frameMs > 33.4 ? 1 : 0;
        f.over50 += frameMs > 50.0 ? 1 : 0;
        f.over100 += frameMs > 100.0 ? 1 : 0;
        f.pluginMs += pluginMs;
        f.pluginMaxMs = std::max(f.pluginMaxMs, pluginMs);
        f.gpuMs += rain_ && config_.enabled ? stats_.gpuTotalMs : 0.0;
    }
    hitchPeakMs_ = std::max(hitchPeakMs_, pluginMs);
    hitchWindow_ += frameMs * 0.001;
    if (hitchWindow_ >= 10.0) {
        stats_.cpuPluginPeakMs = hitchPeakMs_;
        hitchPeakMs_ = 0.0;
        hitchWindow_ = 0.0;
    }
    // Not the first frames, loading screens or a paused game's long frames.
    const bool stutter = stats_.frames > 300 && usualMs > 0.0 && frameMs > std::max(50.0, 3.0 * usualMs) && frameMs < 1000.0;
    if (stutter) ++stats_.hitches;
    if (!stutter && pluginMs < 6.0) return;
    // (the clock's seconds: until 2026-11-12 frames times the usual frame time, which jumped back when the frame rate rose, and
    // a player's log then held 356 hitches unlogged for 4 minutes)
    LARGE_INTEGER clock;
    QueryPerformanceCounter(&clock);
    const double now = static_cast<double>(clock.QuadPart) / static_cast<double>(qpcFreq_.QuadPart);
    if (now - hitchLoggedAt_ < 10.0) {
        ++hitchUnlogged_;
        return;
    }
    LogInfo("{}: frame {:.1f} ms (usual {:.1f} ms); plugin CPU {:.2f} ms this frame{}{}{}", stutter ? "Frame hitch" : "Slow plugin frame", frameMs,
            usualMs, pluginMs, parts.empty() ? "" : " [", parts.empty() ? "" : parts + "]",
            hitchUnlogged_ ? std::format(" ({} more since the last line)", hitchUnlogged_) : std::string());
    hitchLoggedAt_ = now;
    hitchUnlogged_ = 0;
}

void Plugin::DrawUi() {
    const bool showStatsAlways = (config_.debugMode && (config_.showStats || config_.showVectors)) || fogHintLeft_ > 0.0 || waterFaultMonitor_.NoticeShowing() ||
                                 !testLabel_.empty();
    // (the overlay draws nothing with the panel closed and nothing to show: no view of the back buffer made for it - EnsureUiView)
    if (!overlay_.IsOpen() && !showStatsAlways) return;
    if (!EnsureUiView()) return;
    overlay_.Render(uiRtv_, bbWidth_, bbHeight_, [this] { ui::DrawPanel(*this, overlay_.IsOpen()); }, showStatsAlways);
}

} // namespace rr
