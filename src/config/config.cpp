#include "config/config.h"

#include <cstdio>
#include <format>
#include <fstream>
#include <functional>
#include <optional>
#include <sstream>
#include <string_view>
#include <utility>

#include "config/ini.h"

namespace rr {
namespace {

struct Field {
    const char* section;
    const char* key;
    std::string comment;
    std::function<std::string(const Config&)> get;
    // Returns an error message when the text is invalid (the default is kept).
    std::function<std::optional<std::string>(Config&, std::string_view)> set;
};

Field BoolField(const char* sec, const char* key, std::string comment, bool Config::*m) {
    return {sec, key, comment + " (true/false)",
            [m](const Config& c) { return std::string(c.*m ? "true" : "false"); },
            [m](Config& c, std::string_view v) -> std::optional<std::string> {
                auto b = ParseBoolValue(v);
                if (!b) return std::string("expected true/false");
                c.*m = *b;
                return std::nullopt;
            }};
}

Field FloatField(const char* sec, const char* key, std::string comment, float Config::*m, float lo, float hi) {
    return {sec, key, comment + std::format(" ({}..{})", FormatFloatValue(lo), FormatFloatValue(hi)),
            [m](const Config& c) { return FormatFloatValue(c.*m); },
            [m, lo, hi](Config& c, std::string_view v) -> std::optional<std::string> {
                auto d = ParseDoubleValue(v);
                if (!d) return std::string("expected a number");
                const double clamped = *d < lo ? lo : (*d > hi ? hi : *d);
                c.*m = static_cast<float>(clamped);
                if (clamped != *d) return std::format("{} is outside {}..{}, clamped to {}", *d, lo, hi, clamped);
                return std::nullopt;
            }};
}

Field U32Field(const char* sec, const char* key, std::string comment, std::uint32_t Config::*m) {
    return {sec, key, std::move(comment), [m](const Config& c) { return std::to_string(c.*m); },
            [m](Config& c, std::string_view v) -> std::optional<std::string> {
                auto i = ParseIntValue(v);
                if (!i || *i < 0 || *i > 0xFFFFFFFFll) return std::string("expected an unsigned integer");
                c.*m = static_cast<std::uint32_t>(*i);
                return std::nullopt;
            }};
}

Field StringField(const char* sec, const char* key, std::string comment, std::string Config::*m,
                  std::function<bool(std::string_view)> validate = {}) {
    return {sec, key, std::move(comment), [m](const Config& c) { return c.*m; },
            [m, validate](Config& c, std::string_view v) -> std::optional<std::string> {
                if (validate && !validate(v)) return std::string("invalid value");
                c.*m = std::string(v);
                return std::nullopt;
            }};
}

template <class E>
Field EnumField(const char* sec, const char* key, std::string comment, E Config::*m, std::initializer_list<E> values) {
    std::vector<E> all(values);
    std::string options;
    for (E e : all) options += (options.empty() ? "" : "/") + std::string(ToString(e));
    return {sec, key, comment + " (" + options + ")", [m](const Config& c) { return std::string(ToString(c.*m)); },
            [m, all](Config& c, std::string_view v) -> std::optional<std::string> {
                for (E e : all)
                    if (IEquals(v, ToString(e))) {
                        c.*m = e;
                        return std::nullopt;
                    }
                return std::string("unknown option");
            }};
}

Field HotkeyField(const char* sec, const char* key, std::string comment, Hotkey Config::*m) {
    return {sec, key, std::move(comment), [m](const Config& c) { return FormatHotkey(c.*m); },
            [m](Config& c, std::string_view v) -> std::optional<std::string> {
                auto hk = ParseHotkey(v);
                if (!hk) return std::string("invalid key combination (examples: ALT+R, CTRL+SHIFT+R, F10)");
                c.*m = *hk;
                return std::nullopt;
            }};
}

// A hotkey that may be unbound: NONE (or nothing) leaves it off.
Field OptionalHotkeyField(const char* sec, const char* key, std::string comment, Hotkey Config::*m) {
    return {sec, key, std::move(comment), [m](const Config& c) { return FormatHotkey(c.*m); },
            [m](Config& c, std::string_view v) -> std::optional<std::string> {
                const std::string_view t = Trim(v);
                if (t.empty() || IEquals(t, "NONE")) {
                    c.*m = Hotkey{};
                    return std::nullopt;
                }
                auto hk = ParseHotkey(t);
                if (!hk) return std::string("invalid key combination (examples: CTRL+SHIFT+R, F10, NONE)");
                c.*m = *hk;
                return std::nullopt;
            }};
}

bool IsSeedText(std::string_view v) {
    if (IEquals(Trim(v), "auto")) return true;
    auto i = ParseIntValue(v);
    return i && *i >= 0 && *i <= 0xFFFFFFFFll;
}

bool IsLanguageText(std::string_view v) {
    v = Trim(v);
    for (const char* l : {"pt-BR", "en", "ru", "zh", "ja", "es", "pl", "de", "tr", "ko", "it"})
        if (IEquals(v, l)) return true;
    return v.empty();
}

// A comma-separated list of the panel tabs whose settings are set aside (ui::DefaultTabsMask), or empty.
bool IsTabListText(std::string_view v) {
    while (!v.empty()) {
        const size_t comma = v.find(',');
        const std::string_view token = Trim(v.substr(0, comma));
        bool known = token.empty();
        for (const char* t : {"rain", "look", "water", "wind", "wipers", "glass"})
            if (IEquals(token, t)) known = true;
        if (!known) return false;
        if (comma == std::string_view::npos) break;
        v.remove_prefix(comma + 1);
    }
    return true;
}

bool IsLogLevelText(std::string_view v) {
    for (const char* n : {"ERROR", "WARN", "INFO", "DEBUG", "TRACE"})
        if (IEquals(v, n)) return true;
    return false;
}

const std::vector<Field>& Schema() {
    static const std::vector<Field> fields = [] {
        using C = Config;
        std::vector<Field> f;
        // General
        f.push_back(BoolField("General", "WelcomeSeen", "The first-run guide was read", &C::welcomeSeen));
        f.push_back(BoolField("General", "Enabled", "Master switch of the plugin", &C::enabled));
        f.push_back(BoolField("General", "RainSimulation", "Run the windshield water simulation", &C::rainSimulation));
        f.push_back(HotkeyField("General", "MenuHotkey", "Opens/closes the in-game panel (e.g. ALT+R, CTRL+SHIFT+R, F10)", &C::menuHotkey));
        f.push_back(OptionalHotkeyField("General", "MenuHotkey2", "A second combination that opens/closes the panel (default CTRL+SHIFT+R; NONE: only MenuHotkey)",
                                        &C::menuHotkey2));
        f.push_back(StringField("General", "LogLevel", "Log verbosity (ERROR/WARN/INFO/DEBUG/TRACE)", &C::logLevel, IsLogLevelText));
        f.push_back(StringField("General", "Language", "Panel language: pt-BR, en, ru, zh, ja, es, pl, de, tr, ko or it (empty: asked when the panel first opens)", &C::language,
                                IsLanguageText));
        f.push_back(StringField("General", "DefaultTabs",
                                "Panel tabs whose settings are set aside for the defaults, which follow the game "
                                "(comma list of rain, look, water, wind, wipers, glass; empty: none)",
                                &C::defaultTabs, IsTabListText));
        f.push_back(BoolField("General", "ExpertPanel",
                              "Reserved for a simpler panel that is not in this version: no effect", &C::expertPanel));
        // Rain
        f.push_back(FloatField("Rain", "Intensity", "Manual rain intensity: 0.1 drizzle, 0.3 light, 0.5 moderate, 0.75 heavy, 1 storm", &C::intensity, 0.0f, 1.0f));
        f.push_back(FloatField("Rain", "DropDensity", "Multiplier on the number of drops hitting the glass", &C::dropDensity, 0.0f, 3.0f));
        f.push_back(FloatField("Rain", "DropSize", "Multiplier on the size of deposited drops", &C::dropSize, 0.25f, 3.0f));
        f.push_back(FloatField("Rain", "SmallDroplets", "Amount of micro droplets", &C::smallDroplets, 0.0f, 2.0f));
        f.push_back(FloatField("Rain", "TrailDroplets", "Droplets running drops leave behind (0: none) (0..1)", &C::trailDroplets, 0.0f, 1.0f));
        f.push_back(FloatField("Rain", "TrafficSpray", "Water vehicles passing the other way throw on the glass in rain (0: none; disabled in this build while it is reworked) (0..2)", &C::trafficSpray, 0.0f, 2.0f));
        f.push_back(FloatField("Rain", "ImpactMarks", "How much each drop spreads and keeps the shape of its impact (0: all round and alike)", &C::impactMarks, 0.0f, 1.0f));
        f.push_back(FloatField("Rain", "Gravity", "Gravity influence on the water", &C::gravity, 0.0f, 2.0f));
        f.push_back(FloatField("Rain", "WindInfluence", "Ambient wind influence", &C::windInfluence, 0.0f, 3.0f));
        f.push_back(FloatField("Rain", "SpeedInfluence", "Influence of the truck's airflow on the water", &C::speedInfluence, 0.0f, 3.0f));
        f.push_back(FloatField("Rain", "Adhesion", "Water adhesion to the glass (0.75 = clean glass)", &C::adhesion, 0.05f, 2.0f));
        f.push_back(FloatField("Rain", "SurfaceTension", "Surface tension (0.8 = water); higher keeps drops rounder", &C::surfaceTension, 0.2f, 1.5f));
        f.push_back(FloatField("Rain", "TrailLifetime", "Seconds a typical water trail stays wet", &C::trailLifetime, 1.0f, 120.0f));
        f.push_back(FloatField("Rain", "Evaporation", "Drying speed", &C::evaporation, 0.0f, 1.0f));
        f.push_back(FloatField("Rain", "WaterAccumulation", "Build-up of water film in heavy rain", &C::waterAccumulation, 0.0f, 3.0f));
        f.push_back(StringField("Rain", "RandomSeed", "Auto or an integer seed for reproducible rain", &C::randomSeed, IsSeedText));
        // Visual
        f.push_back(FloatField("Visual", "Refraction", "Strength of the lens effect of drops", &C::refraction, 0.0f, 2.0f));
        f.push_back(FloatField("Visual", "Distortion", "Distortion through water films and trails", &C::distortion, 0.0f, 2.0f));
        f.push_back(FloatField("Visual", "Reflection", "Reflection of the cabin/environment on the water", &C::reflection, 0.0f, 2.0f));
        f.push_back(FloatField("Visual", "Specular", "Highlights of bright lights in the water", &C::specular, 0.0f, 2.0f));
        f.push_back(FloatField("Visual", "NightGlare", "Glare halos of lights through wet glass at night", &C::nightGlare, 0.0f, 2.0f));
        f.push_back(FloatField("Visual", "LensBlur",
                               "Detail of the world seen through a drop, in mip levels around what its lens resolves (negative = sharper)",
                               &C::lensBlur, -3.0f, 2.0f));
        f.push_back(FloatField("Visual", "WaterSmoothness", "Smoothness of the water surface (normals blurred over this x each drop's radius)",
                               &C::waterSmoothness, 0.0f, 1.5f));
        f.push_back(FloatField("Visual", "EdgeSoftness", "0 = hard contact line with its dark rim; 1 = only the drop's core shows the world",
                               &C::edgeSoftness, 0.0f, 1.0f));
        f.push_back(FloatField("Visual", "FocusBlur",
                               "Defocus of the water while the eyes focus on the road (0 = sharp like a camera, 1 = pupil-sized blur)",
                               &C::focusBlur, 0.0f, 1.0f));
        f.push_back(FloatField("Visual", "VehicleSpray",
                               "Water the vehicle ahead throws from the road onto the glass (src/simulation/follow_spray.h; 0: off, nothing of it runs; "
                               "1: the physical level; 2: twice); the new water look only (0..2)",
                               &C::vehicleSpray, 0.0f, 2.0f));
        f.push_back(EnumField("Visual", "Quality", "Simulation/render quality", &C::quality,
                              {Quality::Low, Quality::Medium, Quality::High, Quality::Ultra, Quality::Experimental}));
        f.push_back(BoolField("Visual", "DynamicQuality", "Lower the simulation resolution automatically when over budget", &C::dynamicQuality));
        f.push_back(FloatField("Visual", "GpuBudgetMs", "GPU budget for Dynamic Quality", &C::gpuBudgetMs, 0.25f, 10.0f));
        f.push_back(BoolField("Visual", "BusPassengerWindows",
                              "Simulate water on a bus's passenger windows (costs GPU time; off: the game's own drops show there)",
                              &C::busPassengerWindows));
        f.push_back(EnumField("Visual", "WaterLook",
                              "How the water is drawn: Reference (the new look: glassy drops that catch the lights) or Classic (the look until 0.2.0)",
                              &C::waterLook, {WaterLook::Reference, WaterLook::Classic}));
        // Weather
        f.push_back(EnumField("Weather", "RainSource", "Where rain intensity comes from: the game's weather or the Intensity slider", &C::rainSource,
                              {RainSource::Game, RainSource::Manual}));
        f.push_back(BoolField("Weather", "ControlGameWeather", "Let the plugin change the game's weather (console g_set_weather)", &C::controlGameWeather));
        f.push_back(EnumField("Weather", "WeatherPreset", "Weather preset", &C::weatherPreset,
                              {WeatherPreset::Auto, WeatherPreset::Clear, WeatherPreset::Cloudy, WeatherPreset::Rain, WeatherPreset::Storm, WeatherPreset::Custom}));
        f.push_back(FloatField("Weather", "WindSpeed", "Ambient wind speed in m/s", &C::windSpeed, 0.0f, 30.0f));
        f.push_back(FloatField("Weather", "WindDirection", "Direction the wind blows FROM, degrees (0 = north)", &C::windDirection, 0.0f, 360.0f));
        f.push_back(FloatField("Weather", "Gustiness", "Gust strength", &C::gustiness, 0.0f, 1.0f));
        f.push_back(BoolField("Weather", "WindFollowsRain", "The wind freshens with the rain (stronger, gustier, with squalls in heavy rain)",
                              &C::windFollowsRain));
        f.push_back(FloatField("Weather", "StormWind", "Wind added at full rain intensity, m/s", &C::stormWind, 0.0f, 20.0f));
        f.push_back(FloatField("Weather", "RainTransition", "Seconds for rain to start/stop", &C::rainTransition, 0.0f, 300.0f));
        // Wipers
        f.push_back(EnumField("Wipers", "Source", "Wiper state source", &C::wiperSource, {WiperSource::Telemetry, WiperSource::Manual, WiperSource::Off}));
        f.push_back(EnumField("Wipers", "Speed", "Wiper speed when the game only reports 'on'", &C::wiperSpeed,
                              {WiperSpeed::Intermittent, WiperSpeed::Slow, WiperSpeed::Fast}));
        f.push_back(EnumField("Wipers", "ResidueSource", "Where the blades' residue comes from: Game (the damage of the truck's cabin) or Manual (Residue)",
                              &C::residueSource, {BladeWearSource::Game, BladeWearSource::Manual}));
        f.push_back(FloatField("Wipers", "Residue", "Smear and water left behind by the blades with the Manual source: 0 none, 1 heavy", &C::wiperResidue, 0.0f, 1.0f));
        f.push_back(EnumField("Wipers", "BladeWearSource", "Where the blades' wear comes from: Game (the damage of the truck's cabin) or Manual (BladeWear)",
                              &C::bladeWearSource, {BladeWearSource::Game, BladeWearSource::Manual}));
        f.push_back(FloatField("Wipers", "BladeWear", "Wear of the blades with the Manual source: 0 new, 1 worn out (looks only, the truck is not damaged)",
                               &C::bladeWear, 0.0f, 1.0f));
        // Glass
        f.push_back(BoolField("Glass", "AutoCalibrate", "Learn the windshield shape from the depth buffer", &C::autoCalibrate));
        f.push_back(FloatField("Glass", "Distance", "Eye to windshield distance in metres", &C::glassDistance, 0.4f, 2.5f));
        f.push_back(FloatField("Glass", "Rake", "Windshield rake from vertical in degrees", &C::glassRake, 0.0f, 60.0f));
        f.push_back(FloatField("Glass", "Width", "Windshield width in metres", &C::glassWidth, 0.8f, 3.5f));
        f.push_back(FloatField("Glass", "Height", "Windshield height in metres", &C::glassHeight, 0.4f, 2.0f));
        f.push_back(FloatField("Glass", "Bottom", "Height of the windshield bottom edge relative to the eyes, metres", &C::glassBottom, -1.5f, 0.5f));
        f.push_back(FloatField("Glass", "CenterX", "Lateral offset of the windshield centre from the eyes, metres", &C::glassCenterX, -1.5f, 1.5f));
        f.push_back(FloatField("Glass", "CabinDepth",
                               "Surfaces nearer than this many metres (dashboard, pillars, roof) never show water; 0 = off", &C::cabinDepth, 0.0f, 5.0f));
        f.push_back(BoolField("Glass", "SideWindows", "Simulate water on the side windows too", &C::sideWindows));
        f.push_back(BoolField("Glass", "OtherWindows", "Simulate water on roof glass and lower door windows when the truck has them", &C::otherWindows));
        f.push_back(BoolField("Glass", "UseGameGlass", "Put the water only on the truck's real glass, taken from the game's own glass rendering",
                              &C::useGameGlass));
        f.push_back(BoolField("Glass", "GlassReplayTolerance",
                              "The game's glass found again with a depth test that lets through a layer another plugin draws on the glass itself (TM True Realism's body pass): without it the side windows' water can come and go frame to frame",
                              &C::glassReplayTolerance));
        f.push_back(EnumField("Glass", "GameDrops", "The game's own raindrops on its glass: hidden while the plugin draws its water, or kept",
                              &C::gameDrops, {GameDrops::Hide, GameDrops::Keep}));
        f.push_back(BoolField("Glass", "BlankGameDrops",
                              "The game's own raindrop shader swapped for one that draws nothing, so no other plugin can draw the game's drops again (TM True Realism); takes effect at the next game start",
                              &C::blankGameDrops));
        // Dirt
        f.push_back(BoolField("Dirt", "Enabled", "Road dust settles on the windshield as you drive; the washer and the wipers take it off", &C::dirtEnabled));
        f.push_back(FloatField("Dirt", "Amount", "How fast the dust settles (1: faint after about 20 km, full after 80 km)", &C::dirtAmount, 0.25f, 3.0f));
        f.push_back(EnumField("Dirt", "Strength", "How thick the dust looks", &C::dirtStrength,
                              {DirtStrength::Subtle, DirtStrength::Medium, DirtStrength::Strong}));
        f.push_back(BoolField("Dirt", "Insects", "Insects stick to the windshield at speed; the washer and the wipers take them off", &C::dirtInsects));
        f.push_back(BoolField("Dirt", "Birds", "Bird droppings land on the windshield; three washings take them off", &C::dirtBirds));
        f.push_back(BoolField("Dirt", "SideWindows", "The side windows get the road dust too", &C::dirtSideWindows));
        f.push_back(HotkeyField("Dirt", "CleanHotkey", "Washes the whole glass at once (e.g. ALT+K)", &C::cleanHotkey));
        f.push_back(BoolField("Dirt", "CleanOnRefuel", "Stopping at the pump washes the whole glass", &C::dirtCleanOnRefuel));
        f.push_back(BoolField("Dirt", "Tank", "The washer's water runs out after 40 presses; refuelling fills it", &C::washerTank));
        f.push_back(BoolField("Dirt", "DirtRoad", "Dust settles much faster on dirt and gravel", &C::dirtRoad));
        f.push_back(EnumField("Dirt", "Crack", "Cracked windshield: off, always, or from a knock until repaired", &C::crackMode,
                              {CrackMode::Off, CrackMode::On, CrackMode::Auto}));
        f.push_back(HotkeyField("Dirt", "WasherHotkey", "Squirts the windshield washer (e.g. ALT+J, F9)", &C::washerHotkey));
        f.push_back(BoolField("Dirt", "AutoWipe", "The washer also runs the wipers for a few passes, then stops them", &C::washerWipes));
        f.push_back(HotkeyField("Dirt", "WiperKey", "The key the game has on the wipers (ETS2: P)", &C::wiperKey));
        f.push_back(BoolField("Dirt", "Sound", "The washer is heard: the pump and the spray", &C::washerSound));
        f.push_back(FloatField("Dirt", "Volume", "Volume of the washer's sound", &C::washerVolume, 0.0f, 1.0f));
        f.push_back(FloatField("Dirt", "Spray", "How strongly the washer's jets show", &C::washerSpray, 0.2f, 1.5f));
        // Climate
        f.push_back(BoolField("Climate", "InteriorFog", "The inside of the glass fogs up in rain until the air conditioning (the plugin's own, ALT+C) clears it; off: no fog and no air conditioning", &C::interiorFog));
        f.push_back(FloatField("Climate", "FogStrength", "How thick the fog on the inside of the glass gets", &C::fogStrength, 0.0f, 2.0f));
        f.push_back(FloatField("Climate", "FogSpeed", "How fast the glass fogs up and clears (1 = normal)", &C::fogSpeed, 0.25f, 4.0f));
        f.push_back(HotkeyField("Climate", "AcHotkey", "Switches the cabin's air conditioning on/off (e.g. ALT+C, CTRL+SHIFT+C, F9)", &C::acHotkey));
        f.push_back(BoolField("Climate", "AcStartsOn", "Start with the air conditioning on", &C::acStartsOn));
        f.push_back(FloatField("Climate", "AcIntensity",
                               "How hard the air conditioning's fan blows: its sound, how far its air reaches up the glass and how fast it clears it (1 = full speed)",
                               &C::acIntensity, 0.25f, 1.0f));
        f.push_back(FloatField("Climate", "AcVolume", "Volume of the blower's sound (0 = silent)", &C::acVolume, 0.0f, 1.0f));
        f.push_back(BoolField("Climate", "FogHint", "Show the air conditioning's hotkey on screen the first time the glass fogs up in a session",
                              &C::fogHint));
        // Advanced
        f.push_back(EnumField("Advanced", "InjectionPoint", "Where the water is composited", &C::injectionPoint,
                              {InjectionPoint::Auto, InjectionPoint::BeforeUI, InjectionPoint::Present}));
        f.push_back(BoolField("Advanced", "CoverDetection", "Stop new drops under bridges/tunnels", &C::coverDetection));
        f.push_back(FloatField("Advanced", "CoverSensitivity", "Cover detection sensitivity", &C::coverDepthThreshold, 0.0f, 1.0f));
        f.push_back(BoolField("Advanced", "HotReload", "Reload this file automatically when it changes on disk", &C::hotReload));
        // Debug
        f.push_back(BoolField("Debug", "Enabled", "Debug mode (extra overlays and logging)", &C::debugMode));
        f.push_back(BoolField("Debug", "ShowStats", "Show performance/state statistics in the panel", &C::showStats));
        f.push_back(BoolField("Debug", "ShowVectors", "Draw gravity/wind/airflow/rain vectors", &C::showVectors));
        f.push_back(EnumField("Debug", "View", "Debug visualisation", &C::debugView,
                              {DebugView::None, DebugView::Height, DebugView::Film, DebugView::Micro, DebugView::Mask, DebugView::GlassUV,
                               DebugView::Depth, DebugView::Cover, DebugView::GameGlass, DebugView::Contact, DebugView::Refraction, DebugView::Droplets,
                               DebugView::Wipe, DebugView::Sheet, DebugView::Offset, DebugView::Footprint, DebugView::Fog, DebugView::Lip, DebugView::Water}));
        f.push_back(BoolField("Debug", "FixedSeed", "Use DebugSeed for every run (reproducible tests)", &C::fixedSeed));
        f.push_back(U32Field("Debug", "DebugSeed", "Seed used when FixedSeed=true", &C::debugSeed));
        f.push_back(BoolField("Debug", "TestHarness", "Enable the file-based automation interface used by the test scripts", &C::testHarness));
        f.push_back(BoolField("Debug", "FrameDiagnostics", "Log the render-pass structure (for troubleshooting)", &C::frameDiagnostics));
        return f;
    }();
    return fields;
}

} // namespace

const char* ToString(Quality q) {
    switch (q) {
    case Quality::Low: return "Low";
    case Quality::Medium: return "Medium";
    case Quality::High: return "High";
    case Quality::Ultra: return "Ultra";
    case Quality::Experimental: return "Experimental";
    }
    return "Ultra";
}
const char* ToString(WeatherPreset p) {
    switch (p) {
    case WeatherPreset::Auto: return "Auto";
    case WeatherPreset::Clear: return "Clear";
    case WeatherPreset::Cloudy: return "Cloudy";
    case WeatherPreset::Rain: return "Rain";
    case WeatherPreset::Storm: return "Storm";
    case WeatherPreset::Custom: return "Custom";
    }
    return "Auto";
}
const char* ToString(RainSource s) { return s == RainSource::Game ? "Game" : "Manual"; }
const char* ToString(BladeWearSource s) { return s == BladeWearSource::Game ? "Game" : "Manual"; }
const char* ToString(WiperSource s) {
    switch (s) {
    case WiperSource::Telemetry: return "Telemetry";
    case WiperSource::Manual: return "Manual";
    case WiperSource::Off: return "Off";
    }
    return "Telemetry";
}
const char* ToString(WiperSpeed s) {
    switch (s) {
    case WiperSpeed::Intermittent: return "Intermittent";
    case WiperSpeed::Slow: return "Slow";
    case WiperSpeed::Fast: return "Fast";
    }
    return "Slow";
}
const char* ToString(InjectionPoint p) {
    switch (p) {
    case InjectionPoint::Auto: return "Auto";
    case InjectionPoint::BeforeUI: return "BeforeUI";
    case InjectionPoint::Present: return "Present";
    }
    return "Auto";
}
const char* ToString(WasherNozzle n) { return n == WasherNozzle::Blades ? "Blades" : "Base"; }
const char* ToString(DirtStrength s) { return s == DirtStrength::Subtle ? "Subtle" : s == DirtStrength::Strong ? "Strong" : "Medium"; }
const char* ToString(CrackMode m) { return m == CrackMode::On ? "On" : m == CrackMode::Auto ? "Auto" : "Off"; }

const char* ToString(GameDrops d) {
    switch (d) {
    case GameDrops::Keep: return "Keep";
    case GameDrops::Hide: return "Hide";
    }
    return "Hide";
}
const char* ToString(WaterLook l) {
    switch (l) {
    case WaterLook::Classic: return "Classic";
    case WaterLook::Reference: return "Reference";
    }
    return "Reference";
}
const char* ToString(DebugView v) {
    switch (v) {
    case DebugView::None: return "None";
    case DebugView::Height: return "Height";
    case DebugView::Film: return "Film";
    case DebugView::Micro: return "Micro";
    case DebugView::Mask: return "Mask";
    case DebugView::GlassUV: return "GlassUV";
    case DebugView::Depth: return "Depth";
    case DebugView::Cover: return "Cover";
    case DebugView::GameGlass: return "GameGlass";
    case DebugView::Contact: return "Contact";
    case DebugView::Refraction: return "Refraction";
    case DebugView::Droplets: return "Droplets";
    case DebugView::Wipe: return "Wipe";
    case DebugView::Sheet: return "Sheet";
    case DebugView::Offset: return "Offset";
    case DebugView::Footprint: return "Footprint";
    case DebugView::Fog: return "Fog";
    case DebugView::Lip: return "Lip";
    case DebugView::Water: return "Water";
    }
    return "None";
}

ConfigLoadResult ParseConfigText(std::string_view text, Config& out) {
    ConfigLoadResult result;
    result.fileExisted = true;
    std::vector<std::string> iniWarnings;
    const IniDocument doc = IniDocument::Parse(text, &iniWarnings);
    for (auto& w : iniWarnings) result.warnings.push_back(std::move(w));
    for (const Field& f : Schema()) {
        const std::string* v = doc.Find(f.section, f.key);
        if (!v) continue;
        if (auto err = f.set(out, *v)) result.warnings.push_back(std::format("[{}] {}={}: {}", f.section, f.key, *v, *err));
    }
    // Report keys the plugin does not know (typos are the most common configuration mistake). Retired keys are accepted
    // without effect or warning: a player's older file keeps working, and the next save drops them.
    //   [Glass] InteriorFov (until 2026-11-04): replaced the game's field of view; the water now always follows the game's.
    //   [Visual] WetGlass (until 2026-11-09): the blur and veil of the water film over unwiped glass; the drops alone take the view.
    static constexpr std::pair<std::string_view, std::string_view> kRetired[] = {{"Glass", "InteriorFov"}, {"Visual", "WetGlass"}};
    for (const auto& sec : doc.Sections()) {
        for (const auto& e : sec.entries) {
            bool known = false;
            for (const auto& [section, key] : kRetired)
                if (IEquals(section, sec.name) && IEquals(key, e.key)) known = true;
            for (const Field& f : Schema())
                if (IEquals(f.section, sec.name) && IEquals(f.key, e.key)) { known = true; break; }
            if (!known) result.warnings.push_back(std::format("unknown setting [{}] {} (line {}) ignored", sec.name, e.key, e.line));
        }
    }
    result.parsed = true;
    return result;
}

ConfigLoadResult LoadConfig(const std::filesystem::path& path, Config& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::stringstream ss;
    ss << in.rdbuf();
    return ParseConfigText(ss.str(), out);
}

std::string SerializeConfig(const Config& cfg) {
    std::string out =
        "; RealisticRainPlugin configuration - Euro Truck Simulator 2 / American Truck Simulator windshield rain plugin\n"
        "; Generated automatically on first run. Edit while the game runs: changes are hot-reloaded.\n"
        "; Values outside their range are clamped; unknown keys are reported in RealisticRainPlugin.log.\n\n";
    const char* current = nullptr;
    for (const Field& f : Schema()) {
        if (!current || std::string_view(current) != f.section) {
            if (current) out += "\n";
            out += std::format("[{}]\n", f.section);
            current = f.section;
        }
        out += std::format("; {}\n{}={}\n", f.comment, f.key, f.get(cfg));
    }
    return out;
}

std::vector<std::string> ConfigDifferences(const Config& a, const Config& b, bool withOld) {
    std::vector<std::string> out;
    for (const Field& f : Schema()) {
        const std::string va = f.get(a), vb = f.get(b);
        if (va == vb) continue;
        out.push_back(withOld ? std::format("{}.{}: {} -> {}", f.section, f.key, va, vb) : std::format("{}.{}={}", f.section, f.key, vb));
    }
    return out;
}

bool SaveConfig(const std::filesystem::path& path, const Config& cfg, std::string* error) {
    const std::string text = SerializeConfig(cfg);
    auto tmp = path;
    tmp += L".tmp";
    {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        if (!o) {
            if (error) *error = "cannot write " + tmp.string();
            return false;
        }
        o.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!o) {
            if (error) *error = "write failed";
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        // rename over an existing file can fail if another process holds it open; fall back to copy.
        std::filesystem::copy_file(tmp, path, std::filesystem::copy_options::overwrite_existing, ec);
        std::error_code removeEc;
        std::filesystem::remove(tmp, removeEc); // the throwing overload could escape from the game's window procedure
        if (ec) {
            if (error) *error = ec.message();
            return false;
        }
    }
    return true;
}

std::uint32_t ResolveSeed(const Config& cfg, std::uint32_t autoSeed) {
    if (cfg.fixedSeed) return cfg.debugSeed;
    if (auto i = ParseIntValue(cfg.randomSeed)) return static_cast<std::uint32_t>(*i);
    return autoSeed;
}

} // namespace rr
