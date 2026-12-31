#pragma once
// Descriptors of the settings the Alt+R panel edits: .cfg section/key, range, step, display format, pt-BR label and
// tooltip, and the panel page. The panel draws its rows from them; "changed" dots and "restore defaults" use them too.
// No ImGui here: tools/panel_preview --selftest checks the ranges against the config schema (config.cpp).

#include <cstdint>
#include <span>

#include "config/config.h"

namespace rr::ui {

// Panel pages, in tab order (also the PanelPageId order).
// (kPageSchedule, the rain schedule, since 2026-11-16: after CLIMA so the DefaultTabs pages before kPageClimate keep their numbers)
enum PanelPageIndex : int { kPageRain = 0, kPageGraphics, kPageWater, kPageWind, kPageWipers, kPageGlass, kPageClimate, kPageSchedule, kPageSystem, kPageDiagnostics, kPageDirt, kPageHelp, kPageTabs };

// kPageGraphics was the LOOK page ("look", APARÊNCIA) until 2026-11-16 and keeps its slot and its cfg id ([General] DefaultTabs
// "look"); it now gathers every graphics setting: its sub-tabs below.
inline constexpr int kPageLook = kPageGraphics;

// Sub-tabs of the GRAPHICS page (session state of the panel; not part of the cfg).
enum GraphicsTab : int { kGfxRain = 0, kGfxQuality, kGfxWindows, kGfxTabCount };

struct FloatField {
    const char* section;
    const char* key;
    float Config::*member;
    float lo, hi, step;
    const char* fmt;       // printf format of the slider (precision as the .cfg is rounded in the panel)
    const char* unit;      // shown in the value pill ("", "s", "m/s", "m", "ms", "×", "°")
    const char* label;     // row label
    const char* labelIdle; // label while the row has no effect (nullptr: same label)
    const char* tip;
    bool bipolar;          // fills from 0 instead of from the minimum
    int page;
};

struct BoolField {
    const char* section;
    const char* key;
    bool Config::*member;
    const char* label;
    const char* tip;
    int page;
};

struct EnumField {
    const char* section;
    const char* key;
    int (*get)(const Config&);
    void (*set)(Config&, int);
    int count;
    const int* values;          // enum values in display order
    const char* const* labels;  // pt-BR, upper case, display order
    const char* label;
    const char* tip;
    int page;
};

// Settings drawn by hand (hotkey, log level, seeds): only their key and page.
struct OtherField {
    const char* section;
    const char* key;
    int page;
};

std::span<const FloatField> FloatFields();
std::span<const BoolField> BoolFields();
std::span<const EnumField> EnumFields();
std::span<const OtherField> OtherFields();

const FloatField* FindField(float Config::*member);
const BoolField* FindField(bool Config::*member);
const EnumField* FindEnum(const char* section, const char* key);

// Defaults (config.h initialisers).
const Config& Defaults();

// "Changed" = differs from the default by more than half a step (floats) or at all (others).
bool IsChanged(const Config& c, const FloatField& f);
bool IsChanged(const Config& c, const BoolField& f);
bool IsChanged(const Config& c, const EnumField& f);

// Settings of a page that differ from their defaults, and restoring them (except Enabled, MenuHotkey and
// WeatherPreset, which are a master switch, a key binding and an action).
int CountChangedOnPage(const Config& c, int page);
// The sub-tab of the GRAPHICS page a descriptor sits on (-1: not a graphics setting), and its changed settings.
int GraphicsTabOf(const char* section, const char* key);
int CountChangedOnGraphicsTab(const Config& c, int tab);
void RestorePageDefaults(Config& c, int page);

// Index (display order) of the current value of an enum field; 0 if not listed.
int EnumIndex(const Config& c, const EnumField& f);

// Texts in the panel's language (ui/i18n.h): the descriptors hold Brazilian Portuguese, English sits in tables of the same
// order (panel_fields.cpp); the other languages are looked up by the English text (ui/i18n_table.cpp). LabelIdleOf is nullptr when the row keeps its label.
const char* LabelOf(const FloatField& f);
const char* LabelIdleOf(const FloatField& f);
const char* TipOf(const FloatField& f);
const char* LabelOf(const BoolField& f);
const char* TipOf(const BoolField& f);
const char* LabelOf(const EnumField& f);
const char* TipOf(const EnumField& f);
const char* OptionOf(const EnumField& f, int index);
// The English tables line up with the descriptors (same section and key at each index): checked by the unit tests.
bool EnglishTextsMatch();

// Tabs whose settings can be set aside for their defaults ([General] DefaultTabs): CHUVA .. VIDROS. Their ids are the
// panel's page ids ("rain" .. "glass"). Setting aside keeps the user's values; only the copy the rain runs with changes.
// CLIMA (the air conditioning) is not one of them: its switch and hotkey are the player's, not a look to compare.
constexpr int kDefaultTabCount = kPageClimate;
const char* DefaultTabId(int page);
std::uint32_t DefaultTabsMask(const Config& c);
void SetDefaultTabsMask(Config& c, std::uint32_t mask);
// out = user, with the settings of every tab in user's DefaultTabs at their defaults (out may be reused: no allocation once
// its strings are large enough).
void ApplyDefaultTabs(const Config& user, Config& out);

// --- The simple panel ([General] ExpertPanel off) ----------------------------------------------------------------------
// One choice for the rain instead of three settings that had to agree (rain source, game weather control, weather preset):
// the user's own save had water on the glass and none in the world. Each choice sets all of them.
enum class SimpleRain : int { Game = 0, Dry, Rain, Storm };
inline constexpr float kSimpleStormFrom = 0.8f;  // manual intensity from which the choice reads as Storm
inline constexpr float kSimpleRainFrom = 0.05f;  // ... and under which it reads as no rain
// The choice the settings amount to (settings written by the full panel or by hand included).
SimpleRain SimpleRainOf(const Config& c);
// The settings of a choice. Returns the weather preset to ask the game for (Plugin::ApplyWeatherPreset).
WeatherPreset SetSimpleRain(Config& c, SimpleRain choice);
// The weather preset a choice stands for.
WeatherPreset SimpleRainPreset(SimpleRain choice);
// Settings the simple panel does not show that differ from their defaults (they keep acting: the panel says how many).
int CountHiddenChanges(const Config& c);
// Every setting at its default, but the language, the hotkeys, the master switch and ExpertPanel. The weather preset becomes
// Auto: the caller asks the game for it.
void RestoreAllDefaults(Config& c);

} // namespace rr::ui
