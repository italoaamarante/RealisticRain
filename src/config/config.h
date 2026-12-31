#pragma once
// Plugin configuration (RealisticRainPlugin.cfg). Every setting is described once in a schema table
// (config.cpp) that drives defaults, validation/clamping, loading, saving and the comments in the file.

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "config/hotkey.h"

namespace rr {

enum class Quality : int { Low = 0, Medium, High, Ultra, Experimental };
enum class WeatherPreset : int { Auto = 0, Clear, Cloudy, Rain, Storm, Custom };
enum class RainSource : int { Game = 0, Manual };
enum class WiperSource : int { Telemetry = 0, Manual, Off };
enum class BladeWearSource : int { Game = 0, Manual }; // the blades' wear: the cabin's damage in the game, or Wipers.BladeWear
enum class WiperSpeed : int { Intermittent = 0, Slow, Fast };
enum class InjectionPoint : int { Auto = 0, BeforeUI, Present };
enum class DebugView : int { None = 0, Height, Film, Micro, Mask, GlassUV, Depth, Cover, GameGlass, Contact, Refraction, Droplets, Wipe, Sheet, Offset, Footprint, Fog, Lip, Water };
// The game's own raindrops on its glass (in its rain): kept, or hidden while the plugin draws its water
// (gfx::FrameTracker::SetGameGlassDrops).
enum class GameDrops : int { Keep = 0, Hide };
// The water's look (the design notes 26.4, 26.5): Classic, the one until 2026-11-15 (every drop a small lens, defocused); or
// Reference, the one rebuilt after the user's reference (the user's reference look): one surface, one material, drops that
// answer the lights. The user, 2026-11-16: "quero ... ter como escolher entre a nova e a antiga".
enum class WaterLook : int { Classic = 0, Reference };

// The oncoming-vehicle spray (src/simulation/traffic_tracker.h, spray_model.h and the water sheet, shaders/sheet.hlsl) is
// parked. On 2026-11-09 the in-game test and the user's own drive showed the depth tracker taking roadside scenery for
// vehicles coming the other way while the truck moves (1033 passes logged in about 4 minutes of driving, on both sides,
// against 1 while parked), and the sheet breaking up into crowds of big drops. Until that is reworked the plugin treats
// TrafficSpray as 0 whatever the cfg holds: no traffic probe, no spray, an empty sheet. Set this to false to work on it
// again (the design notes, "Situação").
inline constexpr bool kOncomingSprayParked = true;

const char* ToString(Quality q);
const char* ToString(WeatherPreset p);
const char* ToString(RainSource s);
const char* ToString(WiperSource s);
const char* ToString(BladeWearSource s);
const char* ToString(WiperSpeed s);
const char* ToString(InjectionPoint p);
const char* ToString(DebugView v);
const char* ToString(GameDrops d);

// Where the windshield washer's water comes from (shaders/composite.hlsl PSDirt).
enum class WasherNozzle : int { Base = 0, Blades };
const char* ToString(WasherNozzle n);
enum class DirtStrength : int { Subtle = 0, Medium, Strong };
const char* ToString(DirtStrength s);
enum class CrackMode : int { Off = 0, On, Auto };
const char* ToString(CrackMode m);
const char* ToString(WaterLook l);

struct Config {
    // [General]
    bool enabled = true;
    bool rainSimulation = true;
    Hotkey menuHotkey{'B', false, false, true}; // ALT+B (BINO QAP: ALT+R is the original mod's)
    Hotkey menuHotkey2{'B', true, true, false}; // CTRL+SHIFT+B: a second combination for the panel (none: only MenuHotkey)
    std::string logLevel = "INFO";
    std::string language;    // panel language: "pt-BR", "en", "ru", "zh", "ja", "es", "pl", "de", "tr", "ko", or empty (asked the first time the panel opens)
    std::string defaultTabs; // panel tabs whose settings are set aside for their defaults: "rain,look,water,wind,wipers,glass"
    // Reserved. A simple panel - the rain as one choice, the look, a few options - was begun on 2026-11-10 and set aside by the
    // user the same day ("pode deixar a nova UI de fora por enquanto"): its rules are in src/ui/panel_fields (SimpleRain,
    // CountHiddenChanges, RestoreAllDefaults) with their tests, nothing draws it, and this switch - the panel with every
    // setting, for when the simple one is the default - has no effect yet.
    bool expertPanel = false;
    bool welcomeSeen = false; // BINO QAP: the first-run guide was read

    // [Rain]
    float intensity = 0.65f;        // manual rain intensity 0..1 (0.1 drizzle .. 1 storm)
    float dropDensity = 1.25f;      // multiplier on impact rate
    float dropSize = 1.0f;          // multiplier on deposited drop volume
    float smallDroplets = 1.0f;     // micro-droplet layer amount
    float trailDroplets = 1.0f;     // size of the droplets running drops leave behind, as a share of the usual (0: none)
    float impactMarks = 1.0f;       // 0: every drop lands as the same round cap .. 1: spreads and keeps the shape its impact left
    float trafficSpray = 1.0f;      // water vehicles passing the other way throw at the cab in rain (0: none; src/simulation/spray_model.h); read it through EffectiveTrafficSpray
    float gravity = 1.0f;           // gravity influence
    float windInfluence = 1.0f;     // ambient wind influence
    float speedInfluence = 1.0f;    // vehicle-speed (airflow) influence
    float adhesion = 0.75f;         // water adhesion (0.75 = clean automotive glass)
    float surfaceTension = 0.80f;   // 0.8 = water
    float trailLifetime = 18.0f;    // seconds a typical trail stays wet
    float evaporation = 0.15f;      // drying speed 0..1
    float waterAccumulation = 1.3f; // film/accumulation build-up multiplier
    std::string randomSeed = "Auto"; // "Auto" or an integer

    // [Visual]
    float refraction = 1.0f;        // 1 = Snell's law
    float distortion = 0.50f;
    float reflection = 0.50f;
    float specular = 0.85f;
    float nightGlare = 0.50f;
    float focusBlur = 0.10f;        // 0 = drops in sharp focus (camera); 1 = eye focused on the road (pupil-sized blur)
    float vehicleSpray = 0.0f;      // water the vehicle ahead throws from the road onto the glass (src/simulation/follow_spray.h; 0: off, nothing of it runs; 1: physical level; 2: twice); the new water look only
    float lensBlur = -1.0f;         // detail level of the world seen in a drop, in mip levels around the lens's own blur
    float waterSmoothness = 0.5f;   // normals of the water from a level blurred by this x each drop's contact radius
    float edgeSoftness = 0.35f;     // 0 = hard contact line with its dark refraction rim; 1 = only the drop's core shows
    Quality quality = Quality::Ultra;
    bool dynamicQuality = false;
    float gpuBudgetMs = 1.0f;
    // A bus's passenger windows (the salon panes, sim::kLeftSalonWindow / kRightSalonWindow): simulated only when the player turns
    // them on - off, they cost no GPU time and the game's own drops show there (RainSystem::KeepGameDropDraw). Off by default (the
    // user, 2026-11-13). Never touches the windshield, the door windows or any truck.
    bool busPassengerWindows = false;
    // Which look the water is drawn with (WaterLook above). Reference since 2026-11-16 in the user's own builds: he asked for the
    // rebuilt look and for a way to choose ("ter como escolher entre a nova e a antiga"), and judges it by driving. He has NOT yet
    // approved it as what a release ships: before one, this default is his call.
    WaterLook waterLook = WaterLook::Reference;

    // [Weather]
    RainSource rainSource = RainSource::Game;
    bool controlGameWeather = false;
    WeatherPreset weatherPreset = WeatherPreset::Auto;
    float windSpeed = 3.0f;        // m/s
    float windDirection = 225.0f;  // degrees the wind blows FROM (meteorological, 0 = north)
    float gustiness = 0.35f;
    bool windFollowsRain = true;   // the wind freshens with the rain: StormWind more in a storm, gustier, with squalls
    float stormWind = 8.0f;        // m/s added to WindSpeed in a storm (from heavy rain on, sim::WindModel::StormShare)
    float rainTransition = 25.0f;  // seconds for the rain intensity to ramp up/down

    // [Wipers]
    WiperSource wiperSource = WiperSource::Telemetry;
    WiperSpeed wiperSpeed = WiperSpeed::Slow; // speed assumed when the game only reports "wipers on"
    // The blades' residue - the smear and water they leave behind (blade_wear.h ResidueInUse): the cabin's damage in the game, or
    // Wipers.Residue (the user, 2026-11-17: "coloca ela pra seguir o dano da cabine também, ai o Blade residue também ganha opção de game
    // ou manual").
    BladeWearSource residueSource = BladeWearSource::Game;
    float wiperResidue = 0.5f;               // 0 new .. 1 worn, with the Manual source
    // The blades' wear (src/simulation/blade_wear.h): the game's damage of the cabin, or a value of the player's own - the worn
    // look without a damaged truck.
    BladeWearSource bladeWearSource = BladeWearSource::Game;
    float bladeWear = 0.5f;                  // 0 new .. 1 worn out, with the Manual source

    // [Glass] (defaults used before per-truck calibration exists)
    bool autoCalibrate = true;
    float glassDistance = 1.0f;   // m from the driver's eyes to the windshield along the view axis
    float glassRake = 12.0f;      // degrees the windshield top leans back from vertical
    float glassWidth = 2.3f;      // m
    float glassHeight = 1.05f;    // m
    float glassBottom = -0.45f;   // m, height of the glass bottom edge relative to the eyes
    float glassCenterX = 0.55f;   // m, lateral offset of the glass centre from the driver's eyes (+ = right)
    float cabinDepth = 1.6f;      // m: surfaces nearer than this (dashboard, pillars, roof) never show water (0 = off)
    bool useGameGlass = true;     // water only on the truck's own glass, taken from the game's glass draw calls
    bool glassReplayTolerance = true; // the game's glass replayed with a depth test that lets a layer drawn on the glass itself (TM True Realism) through
    bool sideWindows = true;
    bool otherWindows = true; // roof glass and lower door windows, when the truck has them

    // [Dirt] road dust on the windshield and the washer (src/simulation/glass_dirt.h)
    bool dirtEnabled = true;
    DirtStrength dirtStrength = DirtStrength::Medium;
    bool dirtInsects = true;                 // insects that stick to the glass at speed
    bool dirtBirds = true;                   // bird droppings land on the glass, parked or driving
    bool dirtSideWindows = true;             // the side windows get the road dust too
    bool washerTank = true;                  // the washer's water runs out; refuelling fills it
    bool dirtRoad = true;                    // dust settles much faster on dirt and gravel
    CrackMode crackMode = CrackMode::Off;    // cracked windshield (off by default: TM True Realism has its own)
    Hotkey cleanHotkey{'K', false, false, true};  // ALT+K: the whole glass washed
    bool dirtCleanOnRefuel = true;                // stopping at the pump washes the glass
    float dirtAmount = 1.0f;                      // how fast the dust settles (1: faint after about 20 km, full after 80 km)
    WasherNozzle washerNozzle = WasherNozzle::Base;
    Hotkey washerHotkey{'J', false, false, true}; // ALT+J: squirt the washer
    bool washerWipes = true;                      // the washer runs the truck's wipers for a few passes (presses the game's wiper key)
    Hotkey wiperKey{'P', false, false, false};    // the game's own wiper key
    bool washerSound = true;                      // the pump and the spray, heard (src/audio/washer_sound.h)
    float washerVolume = 0.75f;                   // 0..1
    float washerSpray = 0.7f;                     // 0.2..1.5: how strongly the washer's jets show on the glass

    // [Climate] the cabin's air: condensation on the inside of the glass in rain, cleared by the air conditioning
    bool interiorFog = false;       // the glass fogs up on the inside in rain while the air conditioning is off
    float fogStrength = 1.0f;      // how strongly the condensation veils the view (0: none .. 2)
    float fogSpeed = 1.0f;         // how fast the cabin's air turns damp in rain (1: about a minute and a half; 0.25 .. 4)
    Hotkey acHotkey{'C', false, false, true}; // ALT+C: the air conditioning on / off
    bool acStartsOn = false;       // the air conditioning is on when the game starts
    // How hard its blower runs, a share of its full speed (0.25 its lowest .. 1): the fan's pitch and loudness (under acVolume, the
    // master), how far its jets reach up the glass and how fast it clears it (sim::CabinFog::SetFanLevel). 1, full speed, is what the
    // air conditioning always was: the user asked for the control on 2026-11-17 ("controlar intensidade do ar condicionado, com o
    // volume seguindo de acordo com a intensidade, e a velocidade que desembaça também").
    float acIntensity = 1.0f;
    float acVolume = 0.25f;        // the blower's sound (0: silent .. 1)
    bool fogHint = true;           // a line on screen the first time the glass fogs up in a session: the air conditioning's hotkey
    GameDrops gameDrops = GameDrops::Hide; // the game's own raindrops on its glass
    bool blankGameDrops = false;          // the game's raindrop shader swapped for one that draws nothing (another plugin's redraws too); next game start

    // [Advanced]
    InjectionPoint injectionPoint = InjectionPoint::Auto;
    bool coverDetection = true;
    float coverDepthThreshold = 0.5f;
    bool hotReload = true;

    // [Debug]
    bool debugMode = false;
    bool showStats = true;
    bool showVectors = false;
    DebugView debugView = DebugView::None;
    bool fixedSeed = false;
    std::uint32_t debugSeed = 1337;
    bool testHarness = false;
    bool frameDiagnostics = false;
};

struct ConfigLoadResult {
    bool fileExisted = false;
    bool parsed = false;
    std::vector<std::string> warnings;
};

// Reads `path`; missing keys keep their defaults, invalid values are reported and replaced by defaults,
// numeric values are clamped to their documented range.
ConfigLoadResult LoadConfig(const std::filesystem::path& path, Config& out);
ConfigLoadResult ParseConfigText(std::string_view text, Config& out);
// Writes the full, commented configuration (atomic: temp file + rename).
bool SaveConfig(const std::filesystem::path& path, const Config& cfg, std::string* error = nullptr);
std::string SerializeConfig(const Config& cfg);
// Diagnostics (the log): the settings whose values differ between `a` and `b`, in the file's order - "Section.Key=<b's value>",
// or with `withOld` "Section.Key: <a's> -> <b's>". Against a default Config: what a player changed.
std::vector<std::string> ConfigDifferences(const Config& a, const Config& b, bool withOld = false);
// Effective seed: fixed seed when requested, a parsed RandomSeed integer, or a time-based seed for "Auto".
std::uint32_t ResolveSeed(const Config& cfg, std::uint32_t autoSeed);
// The traffic spray the plugin uses: 0 while kOncomingSprayParked, else the cfg's TrafficSpray (the value stays in the cfg).
inline float EffectiveTrafficSpray(const Config& cfg) { return kOncomingSprayParked ? 0.0f : cfg.trafficSpray; }

} // namespace rr
