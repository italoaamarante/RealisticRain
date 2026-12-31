#include "test_framework.h"

#include "config/config.h"

#include <filesystem>
#include <fstream>

using namespace rr;

RR_TEST(Config_ExampleFromSpecParsesWithoutWarnings) {
    const char* spec =
        "[General]\nEnabled=true\nMenuHotkey=ALT+R\n\n"
        "[Rain]\nIntensity=0.65\nDropDensity=1.0\nDropSize=1.0\nGravity=1.0\nWindInfluence=1.0\nSpeedInfluence=1.0\n"
        "Adhesion=0.75\nSurfaceTension=0.80\nTrailLifetime=12.0\nEvaporation=0.15\n\n"
        "[Visual]\nRefraction=0.75\nDistortion=0.50\nSpecular=0.70\nQuality=Ultra\n\n"
        "[Weather]\nControlGameWeather=false\nWeatherPreset=Auto\n\n"
        "[Debug]\nEnabled=false\n";
    Config c;
    auto r = ParseConfigText(spec, c);
    RR_CHECK(r.parsed);
    RR_CHECK(r.warnings.empty());
    RR_CHECK(c.enabled);
    RR_CHECK(c.menuHotkey == *ParseHotkey("ALT+R"));
    RR_CHECK_NEAR(c.intensity, 0.65, 1e-6);
    RR_CHECK(c.quality == Quality::Ultra);
    RR_CHECK(!c.controlGameWeather);
    RR_CHECK(!c.debugMode);
}

RR_TEST(Config_DefaultsRoundTrip) {
    Config a;
    a.intensity = 0.3f;
    a.menuHotkey = *ParseHotkey("CTRL+SHIFT+F7");
    a.quality = Quality::Medium;
    a.weatherPreset = WeatherPreset::Storm;
    a.randomSeed = "4242";
    a.debugSeed = 99;
    a.glassRake = 18.5f;
    const std::string text = SerializeConfig(a);
    Config b;
    auto r = ParseConfigText(text, b);
    RR_CHECK(r.warnings.empty());
    RR_CHECK_NEAR(b.intensity, 0.3, 1e-6);
    RR_CHECK(b.menuHotkey == a.menuHotkey);
    RR_CHECK(b.quality == Quality::Medium);
    RR_CHECK(b.weatherPreset == WeatherPreset::Storm);
    RR_CHECK_EQ(b.randomSeed, std::string("4242"));
    RR_CHECK_EQ(b.debugSeed, 99u);
    RR_CHECK_NEAR(b.glassRake, 18.5, 1e-5);
    // Serialising again yields the identical text (stable format, no drift).
    RR_CHECK_EQ(SerializeConfig(b), text);
}

RR_TEST(Config_InvalidValuesKeepDefaultsAndWarn) {
    Config c;
    auto r = ParseConfigText("[Rain]\nIntensity=lots\n[General]\nMenuHotkey=ALT+\n[Visual]\nQuality=Insane\n", c);
    RR_CHECK_EQ(r.warnings.size(), size_t{3});
    Config defaults;
    RR_CHECK_NEAR(c.intensity, defaults.intensity, 1e-9);
    RR_CHECK(c.menuHotkey == defaults.menuHotkey);
    RR_CHECK(c.quality == defaults.quality);
}

RR_TEST(Config_ClampsOutOfRange) {
    Config c;
    auto r = ParseConfigText("[Rain]\nIntensity=7\nEvaporation=-1\n", c);
    RR_CHECK_EQ(r.warnings.size(), size_t{2});
    RR_CHECK_NEAR(c.intensity, 1.0, 1e-9);
    RR_CHECK_NEAR(c.evaporation, 0.0, 1e-9);
}

RR_TEST(Config_UnknownKeysAreReported) {
    Config c;
    auto r = ParseConfigText("[Rain]\nIntensty=0.5\n", c);
    RR_CHECK_EQ(r.warnings.size(), size_t{1});
    RR_CHECK(r.warnings[0].find("Intensty") != std::string::npos);
}

// A player's older file with a retired key (Glass.InteriorFov until 2026-11-04) loads without a warning, keeps every other
// value, and the next save leaves the key out.
RR_TEST(Config_RetiredKeysAreAcceptedAndDropped) {
    Config c;
    auto r = ParseConfigText("[Glass]\nInteriorFov=85\nRake=20\n", c);
    RR_CHECK(r.warnings.empty());
    RR_CHECK(ParseConfigText("[glass]\ninteriorfov=0\n", c).warnings.empty());
    RR_CHECK_NEAR(c.glassRake, 20.0, 1e-6);
    RR_CHECK(SerializeConfig(c).find("InteriorFov") == std::string::npos);
}

RR_TEST(Config_EnumsAreCaseInsensitive) {
    Config c;
    auto r = ParseConfigText("[Visual]\nquality=experimental\n[Weather]\nweatherpreset=CLOUDY\n", c);
    RR_CHECK(r.warnings.empty());
    RR_CHECK(c.quality == Quality::Experimental);
    RR_CHECK(c.weatherPreset == WeatherPreset::Cloudy);
}

RR_TEST(Config_SeedResolution) {
    Config c;
    RR_CHECK_EQ(ResolveSeed(c, 777u), 777u); // Auto -> caller-provided seed
    c.randomSeed = "1234";
    RR_CHECK_EQ(ResolveSeed(c, 777u), 1234u);
    c.fixedSeed = true;
    c.debugSeed = 1337;
    RR_CHECK_EQ(ResolveSeed(c, 777u), 1337u);
    Config bad;
    auto r = ParseConfigText("[Rain]\nRandomSeed=abc\n", bad);
    RR_CHECK_EQ(r.warnings.size(), size_t{1});
}

RR_TEST(Config_SaveAndLoadFile) {
    const auto dir = std::filesystem::temp_directory_path() / "rr_config_test";
    std::filesystem::create_directories(dir);
    const auto path = dir / "RealisticRainPlugin.cfg";
    Config a;
    a.menuHotkey = *ParseHotkey("F10");
    std::string err;
    RR_CHECK(SaveConfig(path, a, &err));
    Config b;
    auto r = LoadConfig(path, b);
    RR_CHECK(r.fileExisted);
    RR_CHECK(r.warnings.empty());
    RR_CHECK(b.menuHotkey == a.menuHotkey);
    // Missing file: defaults untouched, not "existed".
    Config d;
    auto missing = LoadConfig(dir / "nope.cfg", d);
    RR_CHECK(!missing.fileExisted);
    std::filesystem::remove_all(dir);
}

RR_TEST(Config_WaterLookChoosesBetweenTheTwoLooks) {
    // The look after the user's reference is the default; "Classic" is the one until 0.2.0, kept as a choice.
    Config c;
    RR_CHECK(c.waterLook == WaterLook::Reference);
    auto r = ParseConfigText("[Visual]\nWaterLook=Classic\n", c);
    RR_CHECK(r.warnings.empty());
    RR_CHECK(c.waterLook == WaterLook::Classic);
    const std::string text = SerializeConfig(c);
    RR_CHECK(text.find("WaterLook=Classic") != std::string::npos);
    Config d;
    RR_CHECK(ParseConfigText(text, d).warnings.empty());
    RR_CHECK(d.waterLook == WaterLook::Classic);
    // A value that is neither keeps the default and says so.
    Config e;
    r = ParseConfigText("[Visual]\nWaterLook=Newest\n", e);
    RR_CHECK_EQ(r.warnings.size(), size_t{1});
    RR_CHECK(e.waterLook == WaterLook::Reference);
}

// The air conditioning's intensity (2026-11-17): full speed by default - what it always was -, saved and read back, held to 0.25..1.
RR_TEST(Config_AcIntensityDefaultsToFullSpeedAndClamps) {
    Config c;
    RR_CHECK(c.acIntensity == 1.0f && c.acVolume == 0.25f);
    RR_CHECK(SerializeConfig(c).find("\nAcIntensity=1\n") != std::string::npos);
    auto r = ParseConfigText("[Climate]\nAcIntensity=0.5\n", c);
    RR_CHECK(r.warnings.empty());
    RR_CHECK_NEAR(c.acIntensity, 0.5, 1e-6);
    RR_CHECK_NEAR(c.acVolume, 0.25, 1e-6); // the master volume is its own key
    const std::string text = SerializeConfig(c);
    RR_CHECK(text.find("AcIntensity=0.5") != std::string::npos);
    // In the file between the switch at start and the volume.
    RR_CHECK(text.find("AcStartsOn=") < text.find("AcIntensity=") && text.find("AcIntensity=") < text.find("AcVolume="));
    Config d;
    RR_CHECK(ParseConfigText(text, d).warnings.empty());
    RR_CHECK_NEAR(d.acIntensity, 0.5, 1e-6);
    // Out of range: clamped, with a warning each; not a number: the value is kept, with a warning.
    Config e;
    auto low = ParseConfigText("[Climate]\nAcIntensity=0.1\n", e);
    RR_CHECK_EQ(low.warnings.size(), size_t{1});
    RR_CHECK_NEAR(e.acIntensity, 0.25, 1e-6);
    auto high = ParseConfigText("[Climate]\nAcIntensity=3\n", e);
    RR_CHECK_EQ(high.warnings.size(), size_t{1});
    RR_CHECK_NEAR(e.acIntensity, 1.0, 1e-6);
    Config f;
    auto bad = ParseConfigText("[Climate]\nAcIntensity=max\n", f);
    RR_CHECK_EQ(bad.warnings.size(), size_t{1});
    RR_CHECK(f.acIntensity == 1.0f);
}

// The spray of the vehicle ahead (Visual VehicleSpray, 2026-11-17): off by default, saved and read back, held to 0..2.
RR_TEST(Config_VehicleSprayDefaultsToOffAndClamps) {
    Config c;
    RR_CHECK(c.vehicleSpray == 0.0f);
    RR_CHECK(SerializeConfig(c).find("\nVehicleSpray=0\n") != std::string::npos);
    auto r = ParseConfigText("[Visual]\nVehicleSpray=1.5\n", c);
    RR_CHECK(r.warnings.empty());
    RR_CHECK_NEAR(c.vehicleSpray, 1.5, 1e-6);
    const std::string text = SerializeConfig(c);
    RR_CHECK(text.find("VehicleSpray=1.5") != std::string::npos);
    Config d;
    RR_CHECK(ParseConfigText(text, d).warnings.empty());
    RR_CHECK_NEAR(d.vehicleSpray, 1.5, 1e-6);
    Config e;
    auto low = ParseConfigText("[Visual]\nVehicleSpray=-1\n", e);
    RR_CHECK_EQ(low.warnings.size(), size_t{1});
    RR_CHECK_NEAR(e.vehicleSpray, 0.0, 1e-6);
    auto high = ParseConfigText("[Visual]\nVehicleSpray=5\n", e);
    RR_CHECK_EQ(high.warnings.size(), size_t{1});
    RR_CHECK_NEAR(e.vehicleSpray, 2.0, 1e-6);
    // The oncoming-traffic key stays in the file next to it.
    RR_CHECK(text.find("TrafficSpray=") != std::string::npos);
}

RR_TEST(Config_SecondMenuHotkeyDefaultsToCtrlShiftRAndMayBeNone) {
    Config c;
    RR_CHECK(c.menuHotkey2 == *ParseHotkey("CTRL+SHIFT+B"));
    RR_CHECK(!(c.menuHotkey2 == c.menuHotkey));
    // NONE turns it off, and is written back as NONE.
    auto r = ParseConfigText("[General]\nMenuHotkey2=NONE\n", c);
    RR_CHECK(r.warnings.empty());
    RR_CHECK(!c.menuHotkey2.Valid());
    RR_CHECK(SerializeConfig(c).find("MenuHotkey2=NONE") != std::string::npos);
    // Any other combination round-trips; a bad one is refused with a warning and leaves the value.
    auto r2 = ParseConfigText("[General]\nMenuHotkey2=F9\n", c);
    RR_CHECK(r2.warnings.empty());
    RR_CHECK(c.menuHotkey2 == *ParseHotkey("F9"));
    auto r3 = ParseConfigText("[General]\nMenuHotkey2=CTRL+\n", c);
    RR_CHECK_EQ(r3.warnings.size(), size_t{1});
    RR_CHECK(c.menuHotkey2 == *ParseHotkey("F9"));
}
