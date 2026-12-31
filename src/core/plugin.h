#pragma once
// Plugin orchestrator: owns every subsystem and connects the game's main thread (SDK callbacks) with the render
// thread (DXGI/D3D11 hooks).

#include <d3d11.h>
#include <dxgi1_4.h>
#include <windows.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "game/game_keys.h"
#include "audio/washer_sound.h"
#include "config/config.h"
#include "core/runtime_stats.h"
#include "debug/hang_watchdog.h"
#include "debug/test_harness.h"
#include "graphics/frame_tracker.h"
#include "simulation/game_clock.h"
#include "simulation/rain_schedule.h"
#include "simulation/water_fault.h"
#include "simulation/weather_director.h"
#include "simulation/weather_request.h"
#include "telemetry/game_memory.h"
#include "telemetry/telemetry.h"
#include "ui/overlay.h"
#include "utils/flight_recorder.h"

struct scs_telemetry_init_params_v100_t;

namespace rr {

class RainSystem;
class AirSound;

class Plugin {
public:
    static Plugin& Instance();
    static void SetModule(HMODULE module) { module_ = module; }
    static HMODULE Module() { return module_; }

    bool Init(std::uint32_t apiVersion, const scs_telemetry_init_params_v100_t* params);
    void Shutdown();

    // Render thread (DXGI hooks).
    void OnPresent(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags);
    void OnBeforeResize(IDXGISwapChain* swapChain);
    void OnAfterResize(IDXGISwapChain* swapChain, HRESULT hr);
    bool OnWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT* result);

    // Game main thread (telemetry frame end).
    void OnGameFrameEnd(const game::TelemetrySnapshot& snapshot);

    // UI actions (render thread).
    Config& MutableConfig() { return config_; }
    // The game's keyboard keys, from the active profile (BINO QAP; game/game_keys.h). Read again every few seconds.
    const game::GameKeys& Keys();
    // The settings the rain runs with: the user's, with the panel tabs listed in DefaultTabs at their defaults (the user's
    // values stay in MutableConfig). Refreshed every frame and on every settings change.
    // (once the simple panel is drawn - [General] ExpertPanel off - tabs set aside for their defaults become the full panel's
    // alone: the simple panel has no tabs, and nothing it cannot show may overrule what it does show. Until then the tabs' panel
    // is the only one, and its tabs set aside apply as before.)
    // (while the rain schedule drives the weather, the water on the glass follows the game's rain, which the schedule drives: the
    // active copy then has RainSource=Game, and the schedule's rain for where the game's cannot be read - RefreshActiveConfig)
    const Config& ActiveConfig() const { return config_.defaultTabs.empty() && !scheduleOwns_ ? config_ : activeConfig_; }
    bool SaveConfig(); // false: not written (stats lastError says why)
    void ReloadConfig();
    // The next key combination pressed becomes the chosen hotkey (Esc cancels); never one the other hotkey already uses.
    enum class HotkeyTarget { None, Menu, AirConditioning, MenuSecondary, Washer, CleanGlass };
    void BeginHotkeyCapture(HotkeyTarget target = HotkeyTarget::Menu) { capture_ = target; }
    bool CapturingHotkey() const { return capture_ != HotkeyTarget::None; }
    HotkeyTarget CapturingTarget() const { return capture_; }
    // The cabin's air conditioning (the game has none: the plugin's own switch); `source` goes to the log.
    void SetAirConditioning(bool on, const std::string& source);
    bool AirConditioning() const;
    // The hint drawn over the game while the panel is closed: the first time in a session the windshield fogs up with the air
    // conditioning off, its hotkey for a few seconds (Climate FogHint). 0: none; else how visible it is now (it fades in and out).
    float FogHintAlpha() const;
    void ShowFogHint(); // for tests: the hint now
    // Water that should be on the glass and is not: in the cab, the game running, and frame after frame no water can be drawn
    // (RainSystem::LastWaterOutcome a fault). Until 2026-11-15 nothing on the screen said so - the panel's status line read "AUTO
    // follows the game" - and with the game's own raindrops left out as well (Glass.GameDrops = Hide) the glass stayed perfectly
    // dry: the players' "nothing works". Now, after a few seconds of it: the game's own raindrops show again (RunFrame), the
    // panel's status line says why, and a notice is drawn over the game while the panel is closed. When a frame counts, the
    // times and the notice's rules: sim::WaterFaultMonitor (simulation/water_fault.h, unit tested); these are its reasons.
    enum WaterFaultReason : int {
        kWaterFaultNone = static_cast<int>(sim::WaterFaultReason::None),
        kWaterFaultOtherDevice = static_cast<int>(sim::WaterFaultReason::OtherDevice),   // the game draws through another device
        kWaterFaultNoDepth = static_cast<int>(sim::WaterFaultReason::NoDepth),           // the scene depth was not found
        kWaterFaultNoProjection = static_cast<int>(sim::WaterFaultReason::NoProjection), // the camera's projection was not found
        kWaterFaultNoPicture = static_cast<int>(sim::WaterFaultReason::NoPicture),       // the picture cannot be drawn on
        kWaterFaultNoGlass = static_cast<int>(sim::WaterFaultReason::NoGlass),           // nothing to draw
    };
    int WaterFault() const { return static_cast<int>(waterFaultMonitor_.Reason()); } // the reason while the fault lasts, else 0
    float WaterNoticeAlpha() const { return waterFaultMonitor_.NoticeAlpha(); }      // 0: no notice now; else how visible it is
    int WaterNoticeReason() const { return static_cast<int>(waterFaultMonitor_.NoticeReason()); }
    // A test's own words drawn large at the top of the screen while the panel is closed (the harness's `label <text>`, empty: none):
    // which of two behaviours a step of an in-game test shows - the user watches those tests, and an A/B with nothing on the screen
    // to tell its halves apart read as "não sei se era o método novo ou antigo" (2026-11-15).
    void SetTestLabel(std::string text) { testLabel_ = std::move(text); }
    const std::string& TestLabel() const { return testLabel_; }
    void QueueConsoleCommand(std::string command);
    // A picture of the game without the panel and a text file with the state that explains it, saved at the next frame in
    // RealisticRainCaptures\relatos for a report (the developer DLL's truck test window, src/core/dev_api.h); LastReport is
    // the picture's path once saved.
    void RequestReport() { reportRequested_ = true; }
    const std::filesystem::path& LastReport() const { return lastReport_; }
    void RequestFrameCapture(int frames);
    void SoilGlass();
    void CleanGlass();
    void NewCrack();
    void RefillWasher();
    int WasherWater() const;
    void SetDrawSkip(int pass, int first, int count) { tracker_.SetDrawSkip(pass, first, count); }
    void SetRainProbe(int frames) { tracker_.SetRainProbe(frames); }
    void ApplyWeatherPreset(WeatherPreset preset);
    // The preset's console commands and the check of the rain asked for (sim::WeatherRequest), without touching the settings: the
    // panel's presets go through ApplyWeatherPreset; the test harness calls this (`weather <preset>`). False in multiplayer.
    bool RequestGameWeather(WeatherPreset preset);
    // Test harness (`game_rain`): the game's rain held at this intensity instead of the manual one; negative: none.
    void HoldGameRain(float intensity) { gameRainHold_ = intensity; }
    // The rain schedule (src/simulation/rain_schedule.h; plan and reasons: the design notes): the player's,
    // from RealisticRainSchedule.cfg beside the settings (no file: off). The panel edits MutableSchedule and calls SaveSchedule.
    const sim::RainSchedule& Schedule() const { return schedule_; }
    sim::RainSchedule& MutableSchedule() { return schedule_; }
    bool SaveSchedule(); // false: not written (the log says why)
    // (what the weather follows: the test harness's first, else the player's as it stood 1 s after its last edit - scheduleSettled_)
    const sim::RainSchedule& ScheduleInUse() const { return scheduleTest_ ? *scheduleTest_ : scheduleSettled_; }
    const sim::ScheduleState& ScheduleNow() const { return scheduleState_; }
    std::optional<sim::UpcomingRain> ScheduleNext(bool onlyHappening) const;
    // A weather chosen by hand while the schedule drives it (a preset tile, the harness's `weather`) stands until the schedule's next
    // change (TakeWeatherByHand, `what` for the log); ResumeSchedule ends it.
    void TakeWeatherByHand(const char* what);
    void ResumeSchedule();
    // Test harness (`schedule ...`): a schedule of the test's own, never saved (nullopt: the player's again); the schedule's clock run
    // `speed` times the game's (1: as it is); a fake PC time in schedule minutes that runs on from now (nullopt: the PC's own). Each
    // puts the weather of the new moment at once, as after a jump.
    void SetScheduleTest(std::optional<sim::RainSchedule> schedule);
    void SetScheduleSpeed(double speed);
    void SetScheduleFakePcClock(std::optional<double> minutes);
    // TruckersMP, or the game's own Convoy (the SDK's multiplayer time offset): the game's weather is never changed then.
    bool InMultiplayer() const;
    void SetPanelOpen(bool open) { overlay_.SetOpen(open); }
    // Test harness (`wrongdevice on|off`): the setup of the players' "no water" logs made on purpose, in a game that has one
    // device - the hooks follow the immediate context of a software device made here, so the game's own draws count as another
    // device's context's, as where a layer presents the game's frames through a device of its own. What must follow: the game's
    // context told by its raindrop shader (hooks::GameShaderContext), the watch, the fault said on the screen. No hand-over
    // ever comes here, so the plugin never moves; `off` puts everything back. Only from the one-device state.
    void TestFollowWrongDevice(bool on);
    void ApplyConfigNow() { ApplyConfigSideEffects(); }
    // The debug view drawn from the next frame on (the test harness's shots): no full apply, nothing saved.
    void ShowDebugView(DebugView view, bool debugMode) {
        config_.debugView = view;
        config_.debugMode = debugMode;
        RefreshActiveConfig();
    }
    void OnConstantData(const void* data, std::size_t size);
    // Where the water goes in ahead of the HUD (test harness `hud_path`): 0 automatic (before the HUD's first draw with a temporal
    // upscaler in the game: UpdateHudPath), 1 before the HUD's first draw, 2 the separate final pass whenever there is one (as before
    // 2026-11-17).
    void SetHudPathMode(int mode) { hudPathMode_ = mode; }
    // Robustness item 3: the scene depth told by the game's raindrop draw (FrameTracker::SetDropAnchor; test harness `drop_anchor`,
    // `depth_wrong`, status "dropAnchor")
    void SetDropAnchor(bool on) { tracker_.SetDropAnchor(on); }
    void ForceDepthWrong(bool on) { tracker_.ForceDepthWrong(on); }
    gfx::FrameTracker::DropAnchorTotals DropAnchorStatus() const { return tracker_.DropAnchorStatus(); }
    RainSystem* Rain() { return rain_.get(); }

    const RuntimeStats& Stats() const { return stats_; }
    const game::TelemetrySnapshot& LastTelemetry() const { return lastTelemetry_; }
    GameMemory& Memory() { return gameMemory_; }
    gfx::FrameTracker& Tracker() { return tracker_; }
    // Diagnostics for a player's report (the panel's Diagnostics page): a ZIP of the log, the settings, the frame captures and the
    // flight recordings of this session plus a recording of the last 20 s and the self-check, in RealisticRainDiagnostics beside the
    // DLL. Returns its path, or an error's words (and the path of the last one in LastPackPath).
    std::string MakeDiagnosticPack();
    const std::string& LastPackPath() const { return lastPackPath_; }
    // The self-check: what the plugin sees now, each with a level (0 fine, 1 a warning, 2 a fault, 3 information), in both languages.
    struct SelfCheck {
        int level = 3;
        std::string namePt, nameEn, detailPt, detailEn;
    };
    std::vector<SelfCheck> SelfChecks() const;
    const std::filesystem::path& ConfigPath() const { return cfgPath_; }
    const std::filesystem::path& Directory() const { return dir_; }

private:
    friend struct PluginPreviewAccess; // tools/panel_preview: fills the statistics and telemetry the panel shows, offline

    Plugin() = default;
    bool InitDevice(IDXGISwapChain* swapChain);
    void ReleaseBackBufferViews();
    void ReleaseFrameReferences();
    bool EnsureBackBufferViews(IDXGISwapChain* swapChain);
    bool EnsureUiView(); // the UI's view of this frame's back buffer, made only in a frame the UI draws (DrawUi)
    void UpdateHudPath(); // where the water goes in ahead of the HUD this frame (hudPathMode_, temporalUpscaler_)
    bool CreateRain(ID3D11Device* device, ID3D11DeviceContext* context);
    // One frame of the plugin's, where the game's frame ends: at the swap chain's Present, or (the game's frames presented
    // through another device) as the game's back buffer is taken, `swapChain` null then.
    void RunFrame(IDXGISwapChain* swapChain);
    // The game drawing on another device than the one its frames are presented through (plugin.cpp, LookForGameDevice).
    void LookForGameDevice(std::uint64_t followedDraws); // followedDraws: the followed context's draws in the same 120 presents
    void ReleasePresentingDevice();
    void AdoptGameDevice(ID3D11DeviceContext* context);
    bool IsHandOver(ID3D11Resource* dst, ID3D11Resource* src) const;
    void OnWatchedCopy(ID3D11DeviceContext* context, ID3D11Resource* dst, ID3D11Resource* src);
    void OnGameCopy(ID3D11Resource* dst, ID3D11Resource* src);
    void PollHotkey();
    bool HotkeyPressed(const Hotkey& hotkey, bool& wasDown);
    void StartAutoWipe();
    void RunAutoWipe(); // (every frame: presses and releases the game's wiper key)
    void PollConfigFile();
    void ApplyConfigSideEffects();
    void RefreshActiveConfig();
    void DrawUi();
    void SaveReport();

    static inline HMODULE module_ = nullptr;

    std::filesystem::path dir_, cfgPath_, logPath_;
    // Report for the developer DLL (SaveReport), and the looking for that DLL (src/core/dev_extension.h).
    bool reportRequested_ = false;
    int devAttachTries_ = 0, devAttachFrames_ = 0;
    std::filesystem::path lastReport_;
    Config config_;
    Config activeConfig_; // config_ with the DefaultTabs at their defaults (see ActiveConfig)
    std::filesystem::file_time_type cfgWriteTime_{};
    double cfgPollTimer_ = 0.0;
    bool frameDiagnosticsDone_ = false;

    Telemetry telemetry_;
    GameMemory gameMemory_;
    sim::WeatherRequest weatherRequest_; // the rain asked of the game (a preset, or the manual rain source), checked against the game's own rain
    float gameRainHold_ = -1.0f; // the test harness's own value for the game's rain (negative: none)
    float gameRainHeld_ = -1.0f; // the intensity the game's bad weather holds now (negative: nothing is held)
    static constexpr float kGameRainPerSecond = 0.25f; // how fast it moves to the wanted one
    bool weatherByManual_ = false;       // ... asked for by the manual rain source, not by a preset: nice weather again when it is switched off
    sim::ManualWeatherHold manualWeatherHold_; // the manual rain holding the game's weather over a preset that is not rain (OnPresent)
    bool manualRainOn_ = false; // the manual source wants the game's rain (sim::ManualRainWanted: on at 0.05, off under 0.03)
    // The rain page's presets (ApplyWeatherPreset): Rain's intensity, how many of the bad weather's skies are drawn from, the draw.
    static constexpr float kPresetRainIntensity = 0.5f;
    static constexpr int kPresetRainSkies = 10;
    std::uint64_t presetSkySeed_ = 0x9E3779B97F4A7C15ull;
    int lastPresetSky_ = -1;
    // The rain schedule (StepSchedule, once a frame after the game's memory is read): its file, the clocks, what it asks of the game,
    // and what the hold below takes from it (the rain to hold, straight to it after a jump, its rate).
    void LoadSchedule(bool atStart);
    void PollScheduleFile();
    bool StepSchedule(double dt, const GameMemoryStatus& memory); // true: the schedule drives the game's weather this frame
    std::filesystem::path schedulePath_;
    std::filesystem::file_time_type scheduleWriteTime_{};
    sim::RainSchedule schedule_;
    // The schedule the weather follows: the panel's edits taken 1 s after the last one (the user, 2026-11-17: dragging a rain's start
    // jitter from 0 to 30 moved the rain's start through every value, and each sent the game its weather - the sky changed twice in
    // a second and a half). The panel and the file keep the live one (schedule_).
    sim::RainSchedule scheduleSettled_;
    bool scheduleEditPending_ = false;
    double scheduleEditAt_ = 0.0;
    static constexpr double kScheduleSettleS = 1.0;
    std::optional<sim::RainSchedule> scheduleTest_;
    sim::GameClock gameClock_;
    sim::PcClock pcClock_;
    sim::WeatherDirector weatherDirector_;
    sim::ScheduleState scheduleState_;
    bool scheduleOwns_ = false, scheduleSnap_ = false, scheduleClockPc_ = false, scheduleForceJump_ = false;
    bool scheduleHoldMissing_ = false; // the hold reached no rain values here (a climate without them): the schedule goes without it
    double scheduleHoldZeroS_ = 0.0;   // ... seconds in a row it reached none (a frame of a load or a region change is not enough)
    bool scheduleWetLogged_ = false;
    float scheduleHold_ = -1.0f, scheduleHoldRate_ = 0.15f;
    double scheduleOverrideUntil_ = -1.0;  // schedule minutes; negative: no weather chosen by hand stands
    double scheduleSpeed_ = 1.0, scheduleSpeedOffset_ = 0.0, scheduleLastClock_ = -1.0;
    std::optional<double> scheduleFakePc_;
    double scheduleFakePcSetAt_ = 0.0;
    double scheduleNextTimer_ = 1e9;
    int scheduleLastPhase_ = -1;
    std::thread scanThread_;
    // The profile's steering camera rotation option, read every 3 s by its own thread (game/steer_setting.h) and handed to the rain.
    std::thread steerThread_;
    std::mutex steerMutex_;
    std::uint64_t steerRead_ = 0, steerSent_ = 0;
    bool steerKnown_ = false, steerOn_ = false, steerReverse_ = true;
    double steerValue_ = 1.0;
    // Hitch report (ReportHitch): the plugin's longest frame of CPU work in the current 10 s, and the log's rate limit.
    void ReportHitch(double frameMs, double usualMs, double presentCpuMs);
    double hitchPeakMs_ = 0.0, hitchWindow_ = 0.0, hitchLoggedAt_ = -1e9;
    int hitchUnlogged_ = 0;
    // Video memory against the OS budget and the per-minute performance line (ReportPerformance).
    void ReportPerformance(double dt);
    IDXGIAdapter3* adapter3_ = nullptr;
    double perfTimer_ = 0.0, vramTimer_ = 0.0, vramPeakMb_ = 0.0;
    int perfLines_ = 0;                // performance lines written: the first comes after 20 s, the others every minute
    bool constantsRateLogged_ = false; // the first megabyte of the game's mapped constants read, and how fast (once)
    int shadowForced_ = 0;             // the constants shadow by a test switch: 1 always, -1 never, 0 by the reading's speed
    bool vrMode_ = false;              // the game was started in VR (-experimental_vr with -openvr, -openxr or -oculus)
    // The command line only says the game was ASKED into a headset. Where its runtime does not start it stays on the screen and no
    // eye picture ever comes - American Truck Simulator with no openvr_api.dll beside its exe: "[openvr] Unable to init entrypoints"
    // in the game's log, and the plugin, still waiting for eyes, drew no water at all (session v345, 2026-11-14). An eye seen once
    // settles it; kVrNoEyeFrames pictures finished on the screen without one, and the water goes into the window after all.
    bool vrEyeSeen_ = false;
    std::uint32_t vrFramesNoEye_ = 0;
    static constexpr std::uint32_t kVrNoEyeFrames = 600;
    std::uint64_t perfFramesAt_ = 0;   // stats_.frames at the last performance line
    // Game frames (the SDK's frame end) while no Present at all has reached the plugin: past kNoPresentGameFrames, one line says so and
    // where Present goes now (a player's log, 2026-11-18: ReShade + OptiScaler with frame generation + DLSS 5 bridge addons, the game
    // drawing 25 s and the panel never opening - and the log silent about it).
    std::uint64_t gameFramesNoPresent_ = 0;
    bool noPresentLogged_ = false;
    static constexpr std::uint64_t kNoPresentGameFrames = 600;
    static constexpr double kShadowBelowMBps = 200.0; // the constants shadow goes on where the mapped constants read slower
    bool vramOver_ = false;
    // Diagnostics for a player's log (src/core/diagnostics.h; every minute in ReportPerformance, the session's at Shutdown): the
    // plugin's frames without the water's work and why (a player's log of 2026-11-12 had 596 frames in a minute without it and
    // nothing said why), the settings changed since the last line, the game paused or not. Counted on the render thread only.
    void LogDiagnosticsMinute();
    std::string PluginFramesText(bool session) const;
    struct FrameCounts {
        std::uint64_t frames = 0, framesOff = 0, framesNoRain = 0, framesNoBackBuffer = 0;
        void Add(const FrameCounts& o) {
            frames += o.frames;
            framesOff += o.framesOff;
            framesNoRain += o.framesNoRain;
            framesNoBackBuffer += o.framesNoBackBuffer;
        }
    };
    FrameCounts frameCounts_, frameTotals_;
    // Frame times (ReportHitch adds each frame; FrameTimesText every minute): their spread, the plugin's share, and how long the
    // game's thread waited inside Present (AfterPresent) - close to the frame time when the GPU (or v-sync) holds the game back,
    // small when its CPU does.
    struct FrameTimes {
        std::array<std::uint32_t, 512> hist{}; // 0.5 ms buckets; the last one holds 255.5 ms and over
        std::uint64_t frames = 0, over33 = 0, over50 = 0, over100 = 0, presentWaits = 0;
        double sumMs = 0.0, maxMs = 0.0, pluginMs = 0.0, pluginMaxMs = 0.0, gpuMs = 0.0, presentWaitMs = 0.0;
        void Add(const FrameTimes& o);
    };
    FrameTimes frameTimes_, frameTimesTotal_;
    static std::string FrameTimesText(const FrameTimes& f);
    void AfterPresent(IDXGISwapChain* sc);
    std::uint64_t presentCallQpc_ = 0;   // when RunFrame handed the frame on to the real Present (0: not this frame)
    std::string SystemText();            // the process's CPU and memory, the machine's free memory, the power source
    std::uint64_t cpuTimeAt_ = 0, cpuWallAt_ = 0; // the process's CPU time (100 ns) and the clock at the last SystemText
    int powerLogged_ = -1;               // 0 mains, 1 battery, 2 battery saver, as last logged (-1 not yet)
    double powerTimer_ = 0.0;
    // The flight recorder (utils/flight_recorder.h): a record of every frame (RecordFrame, at the end of RunFrame); on an anomaly the
    // frame structure is captured at once and, 2 s later, the last 20 s go to a file (WriteRecording, on recordingThread_). Each
    // kind at most once in 10 minutes, at most 8 a session; the folder keeps its newest 40 files.
    void RecordFrame(double dt);
    void WriteRecording(const std::string& name, const std::string& reason);
    std::filesystem::path DiagnosticsDir() const { return dir_ / L"RealisticRainDiagnostics"; }
    std::string SessionStamp() const;
    double SessionSeconds() const;
    FlightRecorder recorder_;
    double lastPluginMs_ = 0.0;        // the plugin's CPU time of the frame (ReportHitch)
    double anomalyAt_[8] = {-1e9, -1e9, -1e9, -1e9, -1e9, -1e9, -1e9, -1e9};
    int recordingsThisSession_ = 0;
    struct PendingRecording {
        bool active = false;
        double dueAt = 0.0;
        std::string name, reason;
    } pendingRecording_;
    std::thread recordingThread_;
    std::string buildLine_;            // diag::BuildIdentity, kept for the recordings' header
    std::string lastPackPath_;
    std::string testLabel_; // (SetTestLabel: drawn by ui::DrawPanel on the thread that sets it)
    bool dxgiProxy_ = false;           // a dxgi.dll of the game's folder is loaded (snowymoon or another proxy)
    std::filesystem::file_time_type sessionStartFile_{}; // the files written since are this session's
    Config loggedConfig_;            // the settings as the log last said them
    int pausedLogged_ = -1;          // the game paused (1) or not (0) as the log last said, -1 not yet
    double pauseLineAt_ = -1e9;      // s (the clock of ReportHitch)
    bool reshadeLogged_ = false;     // ReShade found and described (diagnostics::LogReShade)
    std::uint64_t sessionStartQpc_ = 0;
    gfx::FrameTracker tracker_;
    ui::Overlay overlay_;
    std::unique_ptr<RainSystem> rain_;
    TestHarness harness_;
    // The test scripts' own switch for the harness: the file RealisticRainPlugin.harness next to the DLL, seen at the start, counts
    // while the developer DLL is attached (developer machines only). A session then runs without the player's setting
    // (Debug.TestHarness) being written: American Truck Simulator's cfg has it off, and no test could run there (2026-11-10).
    bool harnessSwitch_ = false, harnessSwitchLogged_ = false;
    HangWatchdog watchdog_;

    // Render-thread state.
    std::atomic<bool> active_{false};
    bool deviceFailed_ = false;
    int cfgRetry_ = 0; // polls since the configuration file was found unreadable (ReloadConfig)
    IDXGISwapChain* swapChain_ = nullptr;
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    HWND hwnd_ = nullptr;
    ID3D11Texture2D* backBuffer_ = nullptr;
    ID3D11RenderTargetView* uiRtv_ = nullptr;
    // Which device the plugin lives on. One: the device of the swap chain it sees presented, the game's own in every setup but
    // one. A driver's frame generation puts a swap chain and a device of its own between the game and the screen: the plugin then
    // moves to the device the game draws on, in steps, each on the thread that owns what it touches (LookForGameDevice).
    enum DeviceMode : int {
        kOneDevice,   // the swap chain's device (frames run at its Present)
        kWatching,    // the game was seen drawing on another device: its copies are looked at for the frame's hand-over
        kHandOverSeen, // found (set on the game's thread): the presenting thread lets go of its device at its next Present
        kReleased,    // done: the game's thread takes the plugin over at the next hand-over
        kGameDevice,  // the plugin lives on the game's device; frames run as the game's back buffer is handed over
    };
    std::atomic<int> deviceMode_{kOneDevice};
    void* watchedContext_ = nullptr;             // the context looked at (identity) from kWatching on
    int watchPresents_ = 0;                      // presents since the watch began
    std::atomic<UINT> presentWidth_{0}, presentHeight_{0}; // the presented swap chain's size
    ID3D11Texture2D* handOverBuffer_ = nullptr;  // kGameDevice: the game's own back buffer, for the length of the frame run on it
    int quietFrames_ = 0;                        // presents counted for the look at another device (every 120: LookForGameDevice)
    std::uint64_t followedDraws_ = 0;            // the followed context's draws since the last look
    void* otherSeen_ = nullptr;                  // the busiest other context at the last look, and its draws then
    std::uint64_t otherDrawsSeen_ = 0;
    int otherDeviceRefusals_ = 0;                // looks that ended without the frame's hand-over being recognised
    int otherDeviceWait_ = 0;                    // presents until the next look after one of those
    bool deviceByCountOff_ = false;              // test switch hooktest_nodevicecount: told by the game's raindrop shader only
    ID3D11Device* wrongDevice_ = nullptr;        // TestFollowWrongDevice: the software device whose context the hooks follow
    ID3D11DeviceContext* wrongContext_ = nullptr;
    std::uint64_t gameFrames_ = 0;               // the game's frames since the last report
    std::atomic<std::uint64_t> layerPresents_{0}; // the layer's presents since the plugin left its device
    std::uint64_t presentsAtReport_ = 0, presentsAtFrame_ = 0; // ... at the last report, at the last frame
    double presentsPerFrame_ = 0.0;              // ... for a frame of the game's, smoothed (the rate on the screen)
    UINT bbWidth_ = 0, bbHeight_ = 0;
    DXGI_FORMAT bbFormat_ = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT bbFormatLogged_ = DXGI_FORMAT_UNKNOWN; // (the format the "Back buffer" line last told)
    int hudPathMode_ = 0;               // SetHudPathMode
    bool temporalUpscaler_ = false;     // a temporal upscaler's library is loaded in the game (DLSS, XeSS, FSR): UpdateHudPath
    std::uint64_t upscalerCheckAt_ = 0; // GetTickCount64 of the next look for one
    LARGE_INTEGER qpcFreq_{}, lastPresent_{};
    bool hotkeyWasDown_ = false, hotkey2WasDown_ = false, acHotkeyWasDown_ = false, washerHotkeyWasDown_ = false, cleanHotkeyWasDown_ = false;
    bool welcomeOpened_ = false; // the panel opened by itself once, for the first-run guide
    game::GameKeys keys_;
    unsigned long long keysReadAt_ = 0;
    int wipeStage_ = 0, wipeTaps_ = 0;    // 0 idle, 1 switching on, 2 wiping, 3 switching off
    double wipeNext_ = 0.0, wipeEnd_ = 0.0, wipeRelease_ = 0.0;
    unsigned short wipeScan_ = 0;         // the key held down now (0: none)
    HotkeyTarget capture_ = HotkeyTarget::None;
    bool acOn_ = false; // the switch while there is no rain system to hold it
    bool fogHintDone_ = false;  // shown, or not needed: the player switched the air conditioning this session
    double fogHintLeft_ = 0.0;  // s it still shows
    // The water that stays away (WaterFault): seconds of it in a row, the reason once latched, the notice.
    void UpdateWaterFault(double dt);
    sim::WaterFaultMonitor waterFaultMonitor_;
    std::string waterFaultTruck_; // the vehicle the monitor's "raindrops seen" stands for
    std::unique_ptr<AirSound> airSound_;
    WasherSound washerSound_; // src/audio/washer_sound.h
    RuntimeStats stats_;
    game::TelemetrySnapshot lastTelemetry_;

    // Main-thread command queue (console commands must run on the game thread).
    std::mutex commandMutex_;
    std::vector<std::string> commands_;
};

} // namespace rr
