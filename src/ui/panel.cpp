#define IMGUI_DEFINE_MATH_OPERATORS
#include "ui/panel.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <windows.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "config/hotkey.h"
#include "config/ini.h"
#include "core/plugin.h"
#include "core/version.h"
#include "core/dev_extension.h"
#include "game/game_info.h"
#include "simulation/rain_model.h"
#include "ui/i18n.h"
#include "ui/number_format.h"
#include "ui/panel_fields.h"
#include "ui/theme.h"
#include "utils/log.h"

// The ALT+R panel: a 1280 x 356 instrument panel docked at the bottom of the screen (scaled with the back buffer, see
// theme.h). Header with the tabs, the live rail on the left (what follows the game by itself right now) and the page of
// the chosen tab as cards of rows. All lengths are written at scale 1 and go through Px(); colours always through
// GetColorU32 so the disabled alpha applies to the hand-drawn parts too. Texts are Tr(pt-BR, en) (ui/i18n.h). No
// per-frame allocation.

namespace rr::ui {
namespace {

using C = Config;

constexpr float kW = 1280.0f, kH = 356.0f, kHeadH = 44.0f, kRailW = 288.0f, kCompactH = 52.0f;
constexpr float kCardW = 474.0f, kContentW = 446.0f, kRowH = 32.0f, kCol2 = 486.0f;
constexpr float kChooserW = 640.0f, kChooserH = 236.0f;

// Persist when the user finishes an edit (slider released, switch/segment/tile clicked).
struct Edits {
    bool save = false;
};

enum class Tone { Neutral, Auto, Manual };
enum class Chip { None, Auto, Manual, Reserve, Off, NoData, Test, GameDecides, Multiplayer, NoConsole, Initial, Expert, InUse };
enum class Icon { Cover, Wiper, Motion, Wind, Rain };

// One live factor of the rail: who is in charge (chip), whether it acts now (lamp), in words.
struct Factor {
    Chip chip = Chip::None;
    ImU32 color = pal::kStrong; // lamp, gauge arc and light bar colour when lit
    bool lit = false;
    char phrase[224] = "";
    char value[96] = ""; // collapsed cell
    char tip[1200] = "";
};

struct Live {
    Factor rain, cover, wipers, motion, wind;
    double target = 0.0; // where the rain is heading (gauge marker)
    bool hasTarget = false;
    double windSpeed = 0.0, windFrom = 0.0; // live wind (m/s) and where it comes from (deg, 0 = north)
};

// Session state (the panel keeps nothing on disk besides the .cfg).
int g_page = kPageRain;
// The wipers page holds one card more (dirty glass) under its first: the panel is taller there.
float PanelHeight() { return g_page == kPageWipers ? 582.0f : kH; }
bool g_compact = false;
int g_requestedPage = -1; // SetPanelPage: kept until that page is drawn
bool g_wasOpen = false;
bool g_multiplayer = false; // TruckersMP loaded (checked when the panel opens)
bool g_devWindow = false;   // the developer DLL's window is shown (src/core/dev_api.h)
ImVec2 g_offset(0.0f, 0.0f);
float g_offsetScale = 0.0f;
ImVec2 g_w0;               // panel window origin (screen)
double g_savedAt = -100.0, g_reloadedAt = -100.0;
bool g_saveOk = true;
ImGuiID g_typeRequest = 0; // a slider whose value pill was clicked: type into it next frame
float g_tabLineX = -1.0f, g_tabLineW = 0.0f;
float g_gauge = -1.0f;
int g_ctxTab = 0;
bool g_confirmReset = false; // the defaults menu asks before resetting
Hotkey g_hotkeyCached{};
bool g_hotkeyInit = false;
char g_hotkeyText[48] = "";
float g_compassStart = 0.0f;
float g_tabsEndX = 0.0f; // screen x where the defaults button ends (set by DrawTabs, read by the header's status text)

// ---------------------------------------------------------------------------------------------------------------------
// Small helpers

ImU32 Cl(ImU32 c, float a = 1.0f) { return ImGui::GetColorU32(c, a); }

ImU32 Mix(ImU32 a, ImU32 b, float t) {
    auto ch = [&](int s) {
        const float x = static_cast<float>((a >> s) & 0xFF), y = static_cast<float>((b >> s) & 0xFF);
        return static_cast<ImU32>(x + (y - x) * t + 0.5f) << s;
    };
    return ch(0) | ch(8) | ch(16) | (a & 0xFF000000u);
}

float Approach(float cur, float target, float tau) {
    return cur + (target - cur) * (1.0f - std::exp(-ImGui::GetIO().DeltaTime / tau));
}

ImVec2 At(float x, float y) { return g_w0 + Px(x, y); }

// Numbers in the panel's language, from a ring of buffers: up to 32 in one snprintf (the measurements use 17).
const char* Num(double v, int decimals) {
    static char ring[32][40];
    static int k = 0;
    char* b = ring[k++ % 32];
    return FormatFixed(b, sizeof(ring[0]), v, decimals);
}

// The frame rate: the game's own, and after a slash the rate on the screen where a layer presents frames of its own in
// between (a driver's frame generation): "98/196".
const char* FpsText(const RuntimeStats& s, int decimals) {
    if (s.presentedFps <= 0.0) return Num(s.fps, decimals);
    static char text[48];
    std::snprintf(text, sizeof(text), "%s/%s", Num(s.fps, decimals), Num(s.presentedFps, decimals));
    return text;
}

const char* HotkeyText(const Config& c) {
    if (!g_hotkeyInit || !(g_hotkeyCached == c.menuHotkey)) {
        const std::string s = FormatHotkey(c.menuHotkey); // only when the binding changes
        std::snprintf(g_hotkeyText, sizeof(g_hotkeyText), "%s", s.c_str());
        g_hotkeyCached = c.menuHotkey;
        g_hotkeyInit = true;
    }
    return g_hotkeyText;
}

// The air conditioning hotkey's text, formatted only when the binding changes.
const char* MenuHotkey2Text(const Config& c) {
    static char text[48] = {};
    static Hotkey cached{};
    static bool init = false;
    if (!init || !(cached == c.menuHotkey2)) {
        const std::string s = c.menuHotkey2.Valid() ? FormatHotkey(c.menuHotkey2) : std::string(Tr("Nenhum", "None"));
        std::snprintf(text, sizeof(text), "%s", s.c_str());
        cached = c.menuHotkey2;
        init = true;
    }
    return text;
}

const char* AcHotkeyText(const Config& c) {
    static Hotkey cached{};
    static bool init = false;
    static char text[48] = "";
    if (!init || !(cached == c.acHotkey)) {
        const std::string s = FormatHotkey(c.acHotkey);
        std::snprintf(text, sizeof(text), "%s", s.c_str());
        cached = c.acHotkey;
        init = true;
    }
    return text;
}

float FontPx(FontRole r, float size) { return Px(size * RoleScale(r)); }

ImVec2 TextSize(FontRole r, float size, const char* s, const char* e = nullptr) {
    return FontOf(r)->CalcTextSizeA(FontPx(r, size), FLT_MAX, 0.0f, s, e);
}

void Txt(ImDrawList* dl, ImVec2 pos, FontRole r, float size, ImU32 col, const char* s, const char* e = nullptr) {
    dl->AddText(FontOf(r), FontPx(r, size), ImFloor(pos), Cl(col), s, e);
}

void TxtRight(ImDrawList* dl, ImVec2 rightTop, FontRole r, float size, ImU32 col, const char* s) {
    Txt(dl, ImVec2(rightTop.x - TextSize(r, size, s).x, rightTop.y), r, size, col, s);
}

void TxtCentered(ImDrawList* dl, ImVec2 center, FontRole r, float size, ImU32 col, const char* s) {
    const ImVec2 sz = TextSize(r, size, s);
    Txt(dl, center - sz * 0.5f, r, size, col, s);
}

// Text cut with an ellipsis to fit maxW.
void TxtFit(ImDrawList* dl, ImVec2 pos, FontRole r, float size, ImU32 col, const char* s, float maxW) {
    if (TextSize(r, size, s).x <= maxW) {
        Txt(dl, pos, r, size, col, s);
        return;
    }
    static const char* kEllipsis = "\xE2\x80\xA6";
    const float ew = TextSize(r, size, kEllipsis).x;
    const char* end = s + std::strlen(s);
    while (end > s) {
        do {
            --end;
        } while (end > s && (static_cast<unsigned char>(*end) & 0xC0) == 0x80);
        if (TextSize(r, size, s, end).x + ew <= maxW) break;
    }
    Txt(dl, pos, r, size, col, s, end);
    Txt(dl, ImVec2(pos.x + TextSize(r, size, s, end).x, pos.y), r, size, col, kEllipsis);
}

// Text at `size`; when wider than maxW, at the largest smaller size (steps of half a pixel, down to minSize) that fits, centred on
// the same line; cut with an ellipsis only if even the smallest is too wide. Long texts of a language (German) shrink a little
// instead of losing their end.
void TxtShrink(ImDrawList* dl, ImVec2 pos, FontRole r, float size, float minSize, ImU32 col, const char* s, float maxW) {
    float sz = size;
    while (sz > minSize && TextSize(r, sz, s).x > maxW) sz -= 0.5f;
    pos.y += (FontPx(r, size) - FontPx(r, sz)) * 0.5f;
    TxtFit(dl, pos, r, sz, col, s, maxW);
}

struct FontScope {
    FontScope(FontRole r, float size) { ImGui::PushFont(FontOf(r), size * RoleScale(r)); }
    ~FontScope() { ImGui::PopFont(); }
    FontScope(const FontScope&) = delete;
    FontScope& operator=(const FontScope&) = delete;
};

int ZoneIndex(double i) {
    if (i <= 0.01) return 0;
    if (i < 0.2) return 1;
    if (i < 0.4) return 2;
    if (i < 0.62) return 3;
    if (i < 0.88) return 4;
    return 5;
}
const char* Zone(double i) {
    switch (ZoneIndex(i)) {
    case 0: return Tr("sem chuva", "no rain");
    case 1: return Tr("garoa", "drizzle");
    case 2: return Tr("chuva fraca", "light rain");
    case 3: return Tr("chuva moderada", "moderate rain");
    case 4: return Tr("chuva forte", "heavy rain");
    default: return Tr("tempestade", "storm");
    }
}
const char* ZoneCaps(double i) {
    switch (ZoneIndex(i)) {
    case 0: return Tr("SEM CHUVA", "NO RAIN");
    case 1: return Tr("GAROA", "DRIZZLE");
    case 2: return Tr("FRACA", "LIGHT");
    case 3: return Tr("MODERADA", "MODERATE");
    case 4: return Tr("FORTE", "HEAVY");
    default: return Tr("TEMPESTADE", "STORM");
    }
}

const char* WiperModeName(int mode) {
    switch (mode) {
    case 0: return Tr("Desligados", "Off");
    case 1: return Tr("Intermitente", "Intermittent");
    case 2: return Tr("Lenta", "Slow");
    case 3: return Tr("Rápida", "Fast");
    case 4: return Tr("Máxima", "Maximum");
    default: return "?";
    }
}
const char* WiperSpeedName(WiperSpeed s) {
    switch (s) {
    case WiperSpeed::Intermittent: return Tr("intermitente", "intermittent");
    case WiperSpeed::Slow: return Tr("lenta", "slow");
    case WiperSpeed::Fast: return Tr("rápida", "fast");
    }
    return "?";
}
const char* WiperWho(const std::string& drive) {
    if (drive == "game") return Tr("palhetas do jogo", "the game's blades");
    if (drive == "tracked") return Tr("palhetas do jogo (rastreadas)", "the game's blades (tracked)");
    if (drive == "model") return Tr("palhetas simuladas", "simulated blades");
    return Tr("medição das palhetas em andamento", "blade measurement in progress");
}

int CompassIndex(double deg) { return static_cast<int>(std::lround(deg / 45.0)) & 7; }
const char* CompassWord(double deg) {
    static const char* const kPt[] = {"norte", "nordeste", "leste", "sudeste", "sul", "sudoeste", "oeste", "noroeste"};
    static const char* const kEn[] = {"north", "northeast", "east", "southeast", "south", "southwest", "west", "northwest"};
    return Tr(kPt[CompassIndex(deg)], kEn[CompassIndex(deg)]);
}
const char* CompassShort(double deg) {
    static const char* const kPt[] = {"N", "NE", "L", "SE", "S", "SO", "O", "NO"};
    static const char* const kEn[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
    return Tr(kPt[CompassIndex(deg)], kEn[CompassIndex(deg)]);
}

const char* WeatherWord(int w) {
    if (w < 0) return Tr("desconhecido", "unknown");
    return w % 2 ? Tr("chuvoso", "rainy") : Tr("tempo bom", "fair");
}

const char* OnOff(bool on) { return on ? Tr("ligado", "on") : Tr("desligado", "off"); }

// ---------------------------------------------------------------------------------------------------------------------
// Chips

struct ChipLook {
    const char* text;
    ImU32 fg, bg, border;
    float bgA, borderA;
    int mark; // 0 none, 1 dot, 2 alert
};

ChipLook LookOf(Chip k) {
    using namespace pal;
    switch (k) {
    case Chip::Auto: return {Tr("AUTO", "AUTO"), kAuto, kAuto, kAuto, 0.14f, 0.55f, 1};
    case Chip::GameDecides: return {Tr("O JOGO DECIDE", "GAME DECIDES"), kAuto, kAuto, kAuto, 0.14f, 0.55f, 1};
    case Chip::Manual: return {Tr("MANUAL", "MANUAL"), kManual, kManual, kManual, 0.14f, 0.55f, 1};
    case Chip::InUse: return {Tr("EM USO", "IN USE"), kManual, kManual, kManual, 0.14f, 0.55f, 0};
    case Chip::Reserve: return {Tr("RESERVA", "FALLBACK"), kManual, kManual, kManual, 0.0f, 1.0f, 2};
    case Chip::Off: return {Tr("DESL.", "OFF"), kText2, kChipGray, kChipGray, 1.0f, 0.0f, 0};
    case Chip::NoData: return {Tr("SEM DADOS", "NO DATA"), kText2, kChipGray, kChipGray, 1.0f, 0.0f, 0};
    case Chip::Multiplayer: return {Tr("MULTIJOGADOR", "MULTIPLAYER"), kText2, kChipGray, kChipGray, 1.0f, 0.0f, 0};
    case Chip::Test: return {Tr("TESTE", "TEST"), kText2, kStrong, kStrong, 0.0f, 1.0f, 0};
    case Chip::Initial: return {Tr("VALORES INICIAIS", "INITIAL VALUES"), kText2, kStrong, kStrong, 0.0f, 1.0f, 0};
    case Chip::Expert: return {Tr("ESPECIALISTA", "EXPERT"), kText2, kStrong, kStrong, 0.0f, 1.0f, 0};
    case Chip::NoConsole: return {Tr("SEM CONSOLE", "NO CONSOLE"), kFault, kFault, kFault, 0.16f, 0.55f, 2};
    case Chip::None: break;
    }
    return {"", kText2, kChipGray, kChipGray, 0.0f, 0.0f, 0};
}

const char* ChipMeaning(Chip k) {
    switch (k) {
    case Chip::Auto: return Tr("Automático: acompanha o jogo, sem necessidade de ajuste.", "Automatic: follows the game, no adjustment needed.");
    case Chip::GameDecides:
        return Tr("O próprio jogo define o clima; o mod não envia comandos.", "The game sets the weather itself; the mod sends no commands.");
    case Chip::Manual: return Tr("Manual: definido por você no painel e salvo na configuração.", "Manual: set by you in the panel and saved in the configuration.");
    case Chip::InUse:
        return Tr("A geometria definida manualmente está em uso, pois a calibração automática está desligada.",
                  "The manual geometry is in use because automatic calibration is off.");
    case Chip::Reserve:
        return Tr("Reserva: o valor do jogo não pôde ser lido, então o valor do painel está sendo usado.",
                  "Fallback: the game's value could not be read, so the panel value is being used.");
    case Chip::Off: return Tr("Desligado.", "Off.");
    case Chip::NoData:
        return Tr("Ainda não há dados do jogo (telemetria indisponível ou valor não lido).", "No game data yet (telemetry unavailable or value not read).");
    case Chip::Multiplayer: return Tr("No TruckersMP, o mod nunca altera o clima do jogo.", "In TruckersMP the mod never changes the game's weather.");
    case Chip::Test: return Tr("Valor definido pela automação de testes.", "Value set by the test automation.");
    case Chip::Initial:
        return Tr("A calibração automática mede o vidro de cada caminhão; estes valores servem apenas como ponto de partida.",
                  "Automatic calibration measures each truck's glass; these values only serve as a starting point.");
    case Chip::Expert:
        return Tr("Ajustes técnicos. Os valores padrão atendem à grande maioria dos casos.", "Technical settings. The defaults suit almost every case.");
    case Chip::NoConsole:
        return Tr("O console do jogo não foi encontrado; os botões de clima não terão efeito.",
                  "The game console was not found; the weather buttons will have no effect.");
    case Chip::None: break;
    }
    return "";
}

float ChipWidth(Chip k, bool mini = false) {
    const ChipLook l = LookOf(k);
    const float text = TextSize(FontRole::Display, mini ? 11.0f : 12.0f, l.text).x;
    const float mark = l.mark == 1 ? Px(5 + 4) : (l.mark == 2 ? Px(10 + 4) : 0.0f);
    return text + mark + Px(14);
}

void DrawAlert(ImDrawList* dl, ImVec2 c, float size, ImU32 col) {
    const float h = size * 0.5f;
    dl->AddTriangle(c + ImVec2(0, -h), c + ImVec2(h, h * 0.8f), c + ImVec2(-h, h * 0.8f), Cl(col), Px(1.2f));
    dl->AddLine(c + ImVec2(0, -h * 0.35f), c + ImVec2(0, h * 0.25f), Cl(col), Px(1.2f));
    dl->AddCircleFilled(c + ImVec2(0, h * 0.55f), Px(0.8f), Cl(col));
}

// Draws a chip with its top-left at `min`; returns its width.
float DrawChip(ImDrawList* dl, ImVec2 min, Chip k, bool mini = false) {
    if (k == Chip::None) return 0.0f;
    const ChipLook l = LookOf(k);
    const float w = ChipWidth(k, mini), h = Px(mini ? 16.0f : 18.0f);
    const ImVec2 max = min + ImVec2(w, h);
    if (l.bgA > 0.0f) dl->AddRectFilled(min, max, Cl(l.bg, l.bgA), Px(4));
    if (l.borderA > 0.0f) dl->AddRect(min, max, Cl(l.border, l.borderA), Px(4), Thin());
    float x = min.x + Px(7);
    const float yc = min.y + h * 0.5f;
    if (l.mark == 1) {
        dl->AddCircleFilled(ImVec2(x + Px(2.5f), yc), Px(2.5f), Cl(l.fg));
        x += Px(9);
    } else if (l.mark == 2) {
        DrawAlert(dl, ImVec2(x + Px(5), yc), Px(9), l.fg);
        x += Px(14);
    }
    const float fs = mini ? 11.0f : 12.0f;
    Txt(dl, ImVec2(x, yc - FontPx(FontRole::Display, fs) * 0.5f), FontRole::Display, fs, l.fg, l.text);
    return w;
}

// ---------------------------------------------------------------------------------------------------------------------
// Vector icons

void DropShape(ImDrawList* dl, ImVec2 c, float r, float d, ImU32 col) {
    const float phi = std::acos(r / d);
    dl->PathLineTo(c - ImVec2(0, d));
    dl->PathArcTo(c, r, -IM_PI * 0.5f + phi, IM_PI * 1.5f - phi);
    dl->PathFillConvex(Cl(col));
}

// 18 x 18 icon with its top-left at `o`.
void DrawIcon(ImDrawList* dl, Icon ic, ImVec2 o, ImU32 col, double wiperAngle = -1e9) {
    auto P = [&](float x, float y) { return o + Px(x, y); };
    const float t = Px(1.6f);
    const ImU32 c = Cl(col);
    switch (ic) {
    case Icon::Cover:
        dl->AddLine(P(2, 5), P(16, 5), c, Px(2));
        dl->AddLine(P(3, 5), P(3, 9), c, t);
        dl->AddLine(P(15, 5), P(15, 9), c, t);
        DropShape(dl, P(9, 12.5f), Px(2.6f), Px(4.6f), col);
        break;
    case Icon::Wiper: {
        dl->PathArcTo(P(9, 14), Px(7), IM_PI, 2.0f * IM_PI);
        dl->PathStroke(c, t);
        const float a = wiperAngle > -1e8 ? -static_cast<float>(wiperAngle) : 200.0f * IM_PI / 180.0f;
        dl->AddLine(P(9, 14), P(9, 14) + ImVec2(std::cos(a), std::sin(a)) * Px(7), c, Px(2));
        dl->AddCircleFilled(P(9, 14), Px(1.4f), c);
        break;
    }
    case Icon::Motion:
        dl->AddLine(P(2, 6), P(12, 6), c, t);
        dl->AddLine(P(5, 9), P(16, 9), c, t);
        dl->AddLine(P(2, 12), P(12, 12), c, t);
        break;
    case Icon::Wind:
        dl->PathLineTo(P(2, 6.5f));
        dl->PathLineTo(P(11, 6.5f));
        dl->PathArcTo(P(11, 4.5f), Px(2), IM_PI * 0.5f, -IM_PI);
        dl->PathStroke(c, t);
        dl->PathLineTo(P(2, 10));
        dl->PathLineTo(P(14, 10));
        dl->PathArcTo(P(14, 12), Px(2), -IM_PI * 0.5f, IM_PI);
        dl->PathStroke(c, t);
        dl->AddLine(P(2, 13.5f), P(8, 13.5f), c, t);
        break;
    case Icon::Rain: DropShape(dl, P(9, 11), Px(4), Px(8), col); break;
    }
}

// A lamp: the icon in the chip's colour with a glow when the factor acts now, dim otherwise.
void DrawLamp(ImDrawList* dl, Icon ic, ImVec2 o, const Factor& f, double wiperAngle = -1e9) {
    if (f.lit) dl->AddCircleFilled(o + Px(9, 9), Px(13), Cl(f.color, 0.12f));
    DrawIcon(dl, ic, o, f.lit ? f.color : pal::kStrong, wiperAngle);
}

// 20 x 20 weather tile icons (index = WeatherPreset).
void DrawWeatherIcon(ImDrawList* dl, int preset, ImVec2 o, ImU32 col) {
    auto P = [&](float x, float y) { return o + Px(x, y); };
    const ImU32 c = Cl(col);
    auto cloud = [&](float dy) {
        dl->AddCircleFilled(P(6.5f, 11.5f - dy), Px(3.2f), c);
        dl->AddCircleFilled(P(10.5f, 9 - dy), Px(4.4f), c);
        dl->AddCircleFilled(P(14.2f, 11.8f - dy), Px(3), c);
        dl->AddRectFilled(P(6.5f, 11.5f - dy), P(14.2f, 14.8f - dy), c);
    };
    switch (preset) {
    case 0:
        dl->AddCircle(P(10, 10), Px(8), c, 0, Px(1.6f));
        TxtCentered(dl, P(10, 10), FontRole::Display, 12, col, "A");
        break;
    case 1:
        dl->AddCircleFilled(P(10, 10), Px(3.6f), c);
        for (int i = 0; i < 8; ++i) {
            const float a = i * IM_PI / 4.0f;
            const ImVec2 d(std::cos(a), std::sin(a));
            dl->AddLine(P(10, 10) + d * Px(5.8f), P(10, 10) + d * Px(8.4f), c, Px(1.6f));
        }
        break;
    case 2: cloud(0.0f); break;
    case 3:
        cloud(3.0f);
        dl->AddLine(P(7, 15), P(6, 18), c, Px(1.6f));
        dl->AddLine(P(10.5f, 15), P(9.5f, 18), c, Px(1.6f));
        dl->AddLine(P(14, 15), P(13, 18), c, Px(1.6f));
        break;
    case 4: {
        cloud(3.0f);
        const ImVec2 bolt[] = {P(11.5f, 12.5f), P(8, 17), P(10.3f, 17), P(9, 20.5f), P(13, 15.2f), P(10.7f, 15.2f), P(12, 12.5f)};
        dl->AddConcavePolyFilled(bolt, 7, c);
        break;
    }
    default:
        for (float x : {5.0f, 10.0f, 15.0f}) dl->AddLine(P(x, 3), P(x, 17), c, Px(1.4f));
        dl->AddCircleFilled(P(5, 7), Px(2.2f), c);
        dl->AddCircleFilled(P(10, 13), Px(2.2f), c);
        dl->AddCircleFilled(P(15, 9), Px(2.2f), c);
        break;
    }
}

void DrawCross(ImDrawList* dl, ImVec2 c, ImU32 col) {
    dl->AddLine(c + Px(-5, -5), c + Px(5, 5), Cl(col), Px(1.6f));
    dl->AddLine(c + Px(-5, 5), c + Px(5, -5), Cl(col), Px(1.6f));
}

void DrawChevron(ImDrawList* dl, ImVec2 c, bool up, ImU32 col) {
    const float s = up ? -1.0f : 1.0f;
    dl->PathLineTo(c + Px(-5, -2 * s));
    dl->PathLineTo(c + Px(0, 3 * s));
    dl->PathLineTo(c + Px(5, -2 * s));
    dl->PathStroke(Cl(col), Px(1.6f));
}

void DrawCheck(ImDrawList* dl, ImVec2 c, ImU32 col) {
    dl->PathLineTo(c + Px(-5, 0));
    dl->PathLineTo(c + Px(-1.5f, 3.5f));
    dl->PathLineTo(c + Px(5, -3.5f));
    dl->PathStroke(Cl(col), Px(2));
}

// An arc turning back on itself (counter-clockwise), the arrow head at its start.
void DrawRestoreIcon(ImDrawList* dl, ImVec2 c, ImU32 col) {
    const float r = Px(5), a0 = -IM_PI / 3.0f, a1 = 7.0f * IM_PI / 6.0f;
    dl->PathArcTo(c, r, a0, a1);
    dl->PathStroke(Cl(col), Px(1.6f));
    const ImVec2 n(std::cos(a0), std::sin(a0)), d(std::sin(a0), -std::cos(a0)); // radial, and the way back along the arc
    const ImVec2 p0 = c + n * r;
    dl->AddTriangleFilled(p0 + d * Px(3.5f), p0 - d * Px(1.0f) + n * Px(2.8f), p0 - d * Px(1.0f) - n * Px(2.8f), Cl(col));
}

// ---------------------------------------------------------------------------------------------------------------------
// Tooltips

// Title (semibold), an optional lead line (primary), the hint (secondary) and up to two footer lines (small, tertiary).
// Always at full opacity, even over a dimmed page.
void Tip(const char* title, const char* body, const char* footer = nullptr, const char* footer2 = nullptr, const char* lead = nullptr) {
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, Px(10, 8));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, Px(0, 4));
    if (ImGui::BeginTooltip()) {
        ImGui::PushTextWrapPos(Px(340));
        if (title && *title) {
            FontScope f(FontRole::UISemibold, 16);
            ImGui::TextUnformatted(title);
        }
        if (lead && *lead) ImGui::TextUnformatted(lead);
        if (body && *body) {
            ImGui::PushStyleColor(ImGuiCol_Text, pal::kText2);
            ImGui::TextUnformatted(body);
            ImGui::PopStyleColor();
        }
        if ((footer && *footer) || (footer2 && *footer2)) {
            FontScope f(FontRole::Display, 12);
            ImGui::PushStyleColor(ImGuiCol_Text, pal::kText3);
            if (footer && *footer) ImGui::TextUnformatted(footer);
            if (footer2 && *footer2) ImGui::TextUnformatted(footer2);
            ImGui::PopStyleColor();
        }
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    ImGui::PopStyleVar(3);
}

bool HoverTip() { return ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip); }

// Menus and confirmations with readable spacing (the page draws with no item spacing), at full opacity.
bool BeginMenuPopup(const char* id) {
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, Px(12, 10));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, Px(8, 8));
    const bool open = ImGui::BeginPopup(id);
    if (!open) ImGui::PopStyleVar(3);
    return open;
}
void EndMenuPopup() {
    ImGui::EndPopup();
    ImGui::PopStyleVar(3);
}

// ---------------------------------------------------------------------------------------------------------------------
// Rows and cards

ImVec2 RowBegin() { return ImGui::GetCursorScreenPos(); }
void RowEnd(ImVec2 o, float h = kRowH) {
    ImGui::SetCursorScreenPos(o);
    ImGui::Dummy(Px(kContentW, h));
}

// The row's label: an invisible button (hover, click, right click), the text, the "changed" dot. Returns the click.
bool Label(ImVec2 o, const char* text, bool idle, bool changed, bool& hovered, float w = 188.0f) {
    ImGui::SetCursorScreenPos(o);
    const bool pressed = ImGui::InvisibleButton("##lbl", Px(w, kRowH));
    if (HoverTip()) hovered = true;
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) ImGui::OpenPopup("##ctx");
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float fs = FontPx(FontRole::UI, 16);
    TxtShrink(dl, ImVec2(o.x, o.y + (Px(kRowH) - fs) * 0.5f - Px(1)), FontRole::UI, 16, 13.5f, idle ? pal::kText3 : pal::kText, text, Px(w - 8));
    if (changed) {
        const ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
        dl->PushClipRect(wp, wp + ws, false);
        dl->AddCircleFilled(ImVec2(o.x - Px(7), o.y + Px(kRowH * 0.5f)), Px(2.5f), Cl(pal::kText2));
        dl->PopClipRect();
    }
    return pressed;
}

// Card: a child window with its own border, a title, an optional readout and chip on the right. Height = 42 + rows.
bool BeginCard(const char* id, float x, float y, float h, const char* title, Chip chip = Chip::None, const char* readout = nullptr,
               const char* chipTip = nullptr, bool scroll = false) {
    ImGui::SetCursorPos(Px(16 + x, 12 + y));
    ImGuiWindowFlags flags = scroll ? 0 : (ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    const bool open = ImGui::BeginChild(id, Px(kCardW, h), ImGuiChildFlags_AlwaysUseWindowPadding, flags);
    if (!open) return false;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
    dl->PushClipRect(wp, wp + ws, false);
    dl->AddRect(wp, wp + ws, Cl(pal::kLineCard), Px(8), Thin());
    dl->AddLine(wp + Px(8, 1), ImVec2(wp.x + ws.x - Px(8), wp.y + Px(1)), Cl(pal::kWhite, 0.05f));
    dl->PopClipRect();
    const ImVec2 o = ImGui::GetCursorScreenPos();
    Txt(dl, o + Px(0, 3), FontRole::Display, 13, pal::kText2, title);
    float right = o.x + Px(kContentW);
    if (chip != Chip::None) {
        const float cw = ChipWidth(chip);
        const ImVec2 cmin(right - cw, o.y + Px(1));
        DrawChip(dl, cmin, chip);
        if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(cmin, cmin + ImVec2(cw, Px(18))))
            Tip(nullptr, chipTip && *chipTip ? chipTip : ChipMeaning(chip));
        right -= cw + Px(8);
    }
    if (readout && *readout) {
        // Between the title and the chip: shrinks, then is cut, when the language's text is long.
        const float room = right - o.x - TextSize(FontRole::Display, 13, title).x - Px(14);
        float sz = 14.0f;
        while (sz > 11.0f && TextSize(FontRole::UI, sz, readout).x > room) sz -= 0.5f;
        const float w = std::min(TextSize(FontRole::UI, sz, readout).x, std::max(room, Px(20)));
        TxtFit(dl, ImVec2(right - w, o.y + Px(10) - FontPx(FontRole::UI, sz) * 0.5f - Px(1)), FontRole::UI, sz, pal::kText2, readout, w);
    }
    ImGui::Dummy(Px(kContentW, 22));
    return true;
}
void EndCard() { ImGui::EndChild(); }

// ---------------------------------------------------------------------------------------------------------------------
// Widgets

const char* UnitGap(const char* unit) {
    return (!std::strcmp(unit, "\xC3\x97") || !std::strcmp(unit, "\xC2\xB0")) ? "" : " "; // × and ° stick to the number
}

// A value with its unit ("0,65", "25 s", "1,00×").
const char* WithUnit(char* out, size_t n, double v, int decimals, const char* unit) {
    std::snprintf(out, n, "%s%s%s", Num(v, decimals), *unit ? UnitGap(unit) : "", *unit ? Tr(unit, unit) : unit);
    return out;
}

// "Padrão: 0,65 · Faixa: 0 a 1 · [Rain] Intensity"
void FloatFooter(char* out, size_t n, const FloatField& f, bool changed) {
    const int d = DecimalsOf(f.fmt);
    char def[40], hi[40];
    WithUnit(def, sizeof(def), Defaults().*f.member, d, f.unit);
    WithUnit(hi, sizeof(hi), f.hi, d, f.unit);
    std::snprintf(out, n, Tr("Padrão: %s · Faixa: %s a %s · [%s] %s%s", "Default: %s · Range: %s to %s · [%s] %s%s"), def, Num(f.lo, d), hi, f.section,
                  f.key, changed ? Tr(" · Alterado", " · Changed") : "");
}

const char* SliderHint() {
    return Tr("Clique no valor para digitar. Ctrl + roda do mouse ajusta em passos finos; clique direito restaura o padrão.",
              "Click the value to type. Ctrl + mouse wheel adjusts in fine steps; right-click restores the default.");
}

const char* NoEffectLead(char* out, size_t n, const char* reason) {
    std::snprintf(out, n, Tr("Sem efeito no momento: %s.", "No effect right now: %s."), reason);
    return out;
}

struct RowOpts {
    const char* idle = nullptr;     // reason the row has no effect now
    ImU32 fill = 0;                 // slider fill (0: neutral)
    const char* pill = nullptr;     // replaces the value in the pill
    ImU32 pillColor = 0;
    const char* extraFooter = nullptr;
};

// Slider with a value pill: ImGui's own slider, invisible, under a hand-drawn track.
void FloatRow(Edits& e, Config& c, float Config::*m, const RowOpts& opt = {}) {
    const FloatField* f = FindField(m);
    if (!f) return;
    float& v = c.*m;
    const float def = Defaults().*m;
    const bool idle = opt.idle != nullptr;
    const bool changed = IsChanged(c, *f);
    ImGui::PushID(f->section);
    ImGui::PushID(f->key);
    const ImVec2 o = RowBegin();
    bool hov = false;
    Label(o, idle && LabelIdleOf(*f) ? LabelIdleOf(*f) : LabelOf(*f), idle, changed, hov);

    ImGui::SetCursorScreenPos(o + Px(196, 4));
    const ImGuiID id = ImGui::GetID("##v");
    const bool typing = ImGui::TempInputIsActive(id);
    static const ImGuiCol kHidden[] = {ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_SliderGrab, ImGuiCol_SliderGrabActive, ImGuiCol_Text};
    if (!typing)
        for (ImGuiCol col : kHidden) ImGui::PushStyleColor(col, ImVec4(0, 0, 0, 0));
    {
        FontScope font(FontRole::Num, 15);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(Px(8), (Px(24) - ImGui::GetFontSize()) * 0.5f));
        if (g_typeRequest == id) {
            ImGui::SetKeyboardFocusHere();
            g_typeRequest = 0;
        }
        ImGui::SetNextItemWidth(Px(170));
        ImGui::SliderFloat("##v", &v, f->lo, f->hi, f->fmt, ImGuiSliderFlags_AlwaysClamp);
        ImGui::PopStyleVar();
    }
    if (!typing) ImGui::PopStyleColor(static_cast<int>(std::size(kHidden)));
    const bool sHov = ImGui::IsItemHovered(), sAct = ImGui::IsItemActive();
    if (HoverTip()) hov = true;
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) ImGui::OpenPopup("##ctx");
    if (ImGui::IsItemDeactivatedAfterEdit()) e.save = true;
    const ImRect bb(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    ImGuiIO& io = ImGui::GetIO();
    if (sHov && io.KeyCtrl && io.MouseWheel != 0.0f) {
        ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
        const float step = f->step * (io.KeyShift ? 10.0f : 1.0f);
        v = std::clamp(std::round((v + (io.MouseWheel > 0.0f ? step : -step)) / f->step) * f->step, f->lo, f->hi);
        e.save = true;
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (!typing) {
        // Same geometry as SliderBehaviorT: grab_padding = 2 px, a float slider's grab is GrabMinSize wide.
        const float g = ImGui::GetStyle().GrabMinSize, pad = 2.0f;
        const float x0 = bb.Min.x + pad + g * 0.5f, x1 = bb.Max.x - pad - g * 0.5f, yc = std::floor((bb.Min.y + bb.Max.y) * 0.5f);
        auto X = [&](float val) { return x0 + (std::clamp(val, f->lo, f->hi) - f->lo) / (f->hi - f->lo) * (x1 - x0); };
        dl->AddRectFilled(ImVec2(x0, yc - Px(2)), ImVec2(x1, yc + Px(2)), Cl(pal::kTrack), Px(2));
        const ImU32 fill = idle ? pal::kText3 : (opt.fill ? opt.fill : pal::kFill);
        const float xs = f->bipolar ? X(0.0f) : x0, xg = X(v);
        dl->AddRectFilled(ImVec2(std::min(xs, xg), yc - Px(2)), ImVec2(std::max(xs, xg), yc + Px(2)), Cl(fill), Px(2));
        if (f->bipolar) dl->AddRectFilled(ImVec2(X(0.0f) - Px(0.5f), yc - Px(4)), ImVec2(X(0.0f) + Px(0.5f), yc + Px(4)), Cl(pal::kText3));
        if (changed) dl->AddRectFilled(ImVec2(X(def) - Px(1), yc - Px(5)), ImVec2(X(def) + Px(1), yc + Px(5)), Cl(pal::kText3));
        if (idle) {
            dl->AddCircleFilled(ImVec2(xg, yc), Px(7), Cl(pal::kCard));
            dl->AddCircle(ImVec2(xg, yc), Px(7), Cl(pal::kText2), 0, Px(1.5f));
        } else {
            if (sAct) dl->AddCircleFilled(ImVec2(xg, yc), Px(14), Cl(pal::kWhite, 0.18f));
            else if (sHov) dl->AddCircleFilled(ImVec2(xg, yc), Px(12), Cl(pal::kWhite, 0.10f));
            const float r = (sHov || sAct) ? Px(8) : Px(7);
            dl->AddCircleFilled(ImVec2(xg, yc), r, Cl(fill));
            dl->AddCircle(ImVec2(xg, yc), r + Px(1), Cl(pal::kCard), 0, Px(2));
        }
    }

    // Value pill: a click types into the slider (next frame).
    ImGui::SetCursorScreenPos(o + Px(374, 4));
    if (ImGui::InvisibleButton("##pill", Px(72, 24))) g_typeRequest = id;
    const bool pHov = ImGui::IsItemHovered();
    if (HoverTip()) hov = true;
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) ImGui::OpenPopup("##ctx");
    {
        const ImVec2 pmin = ImGui::GetItemRectMin(), pmax = ImGui::GetItemRectMax();
        dl->AddRectFilled(pmin, pmax, Cl(pal::kControl), Px(6));
        dl->AddRect(pmin, pmax, (pHov || sHov || sAct || typing) ? Cl(pal::kWhite, 0.40f) : Cl(pal::kLineCard), Px(6), Thin());
        const float yNum = pmin.y + (Px(24) - FontPx(FontRole::Num, 15)) * 0.5f;
        float xr = pmax.x - Px(8);
        if (opt.pill) {
            TxtRight(dl, ImVec2(xr, yNum), FontRole::Num, 15, opt.pillColor ? opt.pillColor : pal::kText, opt.pill);
        } else {
            if (*f->unit) {
                const char* unit = Tr(f->unit, f->unit);
                const float uw = TextSize(FontRole::Display, 12, unit).x;
                Txt(dl, ImVec2(xr - uw, pmin.y + (Px(24) - FontPx(FontRole::Display, 12)) * 0.5f), FontRole::Display, 12, pal::kText3, unit);
                xr -= uw + (*UnitGap(f->unit) ? Px(3) : Px(0.5f));
            }
            TxtRight(dl, ImVec2(xr, yNum), FontRole::Num, 15, idle ? pal::kText2 : pal::kText, Num(v, DecimalsOf(f->fmt)));
        }
    }

    if (BeginMenuPopup("##ctx")) {
        char item[192], d[40];
        std::snprintf(item, sizeof(item), Tr("Restaurar padrão (%s)", "Restore default (%s)"), WithUnit(d, sizeof(d), def, DecimalsOf(f->fmt), f->unit));
        if (ImGui::MenuItem(item, nullptr, false, changed)) {
            v = def;
            e.save = true;
        }
        EndMenuPopup();
    }
    if (hov && !ImGui::IsPopupOpen("##ctx")) {
        char footer[400], lead[400] = "", body[1400];
        FloatFooter(footer, sizeof(footer), *f, changed);
        if (idle) NoEffectLead(lead, sizeof(lead), opt.idle);
        std::snprintf(body, sizeof(body), "%s%s%s", TipOf(*f), opt.extraFooter ? "\n" : "", opt.extraFooter ? opt.extraFooter : "");
        Tip(LabelOf(*f), body, footer, SliderHint(), lead);
    }
    RowEnd(o);
    ImGui::PopID();
    ImGui::PopID();
}

// Switch 36 x 20 at the cursor. Returns true when clicked (the value is already flipped).
bool Switch(const char* id, bool* v, Tone tone, bool idle, bool* hovered = nullptr) {
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton(id, Px(36, 20));
    const bool hv = ImGui::IsItemHovered(), ac = ImGui::IsItemActive();
    if (hovered && HoverTip()) *hovered = true;
    if (pressed) *v = !*v;
    float& k = *ImGui::GetStateStorage()->GetFloatRef(ImGui::GetItemID(), *v ? 1.0f : 0.0f);
    k = Approach(k, *v ? 1.0f : 0.0f, 0.06f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float a = idle ? 0.6f : 1.0f;
    const ImVec2 p1 = p0 + Px(36, 20);
    if (*v) {
        ImU32 on = tone == Tone::Auto ? pal::kAuto : (tone == Tone::Manual ? pal::kManual : pal::kFill);
        if (hv) on = Mix(on, pal::kWhite, 0.12f);
        dl->AddRectFilled(p0, p1, Cl(on, a), Px(10));
    } else {
        dl->AddRectFilled(p0, p1, Cl(hv ? pal::kHover : pal::kControl, a), Px(10));
        dl->AddRect(p0, p1, Cl(hv ? pal::kSwitchHoverBorder : pal::kStrong, a), Px(10), Thin());
    }
    const ImVec2 knob(p0.x + Px(10 + 16 * k), p0.y + Px(10));
    dl->AddCircleFilled(knob, Px(ac ? 8.0f : 7.0f), Cl(*v ? pal::kOnLight : pal::kText2, a));
    return pressed;
}

void SwitchState(ImDrawList* dl, ImVec2 pos, bool on) {
    Txt(dl, pos, FontRole::Display, 11, pal::kText3, on ? Tr("LIGADO", "ON") : Tr("DESLIGADO", "OFF"));
}

void BoolRow(Edits& e, Config& c, bool Config::*m, Tone tone = Tone::Neutral, const char* idleReason = nullptr, bool disabled = false) {
    const BoolField* f = FindField(m);
    if (!f) return;
    bool& v = c.*m;
    const bool idle = idleReason != nullptr;
    const bool changed = IsChanged(c, *f) && !(f->member == &C::enabled);
    ImGui::PushID(f->section);
    ImGui::PushID(f->key);
    const ImVec2 o = RowBegin();
    bool hov = false;
    if (disabled) ImGui::BeginDisabled();
    if (Label(o, LabelOf(*f), idle, changed, hov)) {
        v = !v;
        e.save = true;
    }
    ImGui::SetCursorScreenPos(o + Px(196, 6));
    if (Switch("##v", &v, tone, idle, &hov)) e.save = true;
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) ImGui::OpenPopup("##ctx");
    SwitchState(ImGui::GetWindowDrawList(), o + Px(242, 16) - ImVec2(0, FontPx(FontRole::Display, 11) * 0.5f), v);
    if (disabled) ImGui::EndDisabled();
    if (BeginMenuPopup("##ctx")) {
        const bool d = Defaults().*m;
        char item[128];
        std::snprintf(item, sizeof(item), Tr("Restaurar padrão (%s)", "Restore default (%s)"), OnOff(d));
        if (ImGui::MenuItem(item, nullptr, false, changed)) {
            v = d;
            e.save = true;
        }
        EndMenuPopup();
    }
    if (hov && !ImGui::IsPopupOpen("##ctx")) {
        char footer[320], lead[400] = "";
        std::snprintf(footer, sizeof(footer), Tr("Padrão: %s · [%s] %s%s", "Default: %s · [%s] %s%s"), OnOff(Defaults().*m), f->section, f->key,
                      changed ? Tr(" · Alterado", " · Changed") : "");
        if (idle) NoEffectLead(lead, sizeof(lead), idleReason);
        Tip(LabelOf(*f), TipOf(*f), footer, nullptr, lead);
    }
    RowEnd(o);
    ImGui::PopID();
    ImGui::PopID();
}

// Segmented control at the cursor, `width` at scale 1. Returns the clicked option (-1: none).
int g_segHovered = -1; // the option of the last Seg under the mouse (-1: none): EnumRow's tip for that option alone
int Seg(const char* const* labels, int n, int sel, float width, const ImU32* colors, bool idle, bool* hovered = nullptr) {
    g_segHovered = -1;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float h = Px(28), W = Px(width);
    float tw[8] = {}, sum = 0.0f;
    n = std::min(n, 8);
    for (int i = 0; i < n; ++i) sum += (tw[i] = TextSize(FontRole::Display, 12, labels[i]).x);
    const float extra = std::max(0.0f, W - sum) / static_cast<float>(n);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, p0 + ImVec2(W, h), Cl(pal::kControl), Px(6));
    dl->AddRect(p0, p0 + ImVec2(W, h), Cl(pal::kLineCard), Px(6), Thin());
    float x = p0.x;
    int clicked = -1;
    for (int i = 0; i < n; ++i) {
        ImGui::PushID(i);
        const float w = tw[i] + extra;
        ImGui::SetCursorScreenPos(ImVec2(x, p0.y));
        if (ImGui::InvisibleButton("##seg", ImVec2(w, h))) clicked = i;
        const bool hv = ImGui::IsItemHovered(), ac = ImGui::IsItemActive();
        if (hovered && HoverTip()) *hovered = true;
        if (hv) g_segHovered = i;
        const ImVec2 a(x, p0.y), b(x + w, p0.y + h);
        ImU32 text = hv ? pal::kText : pal::kText2;
        if (i == sel) {
            const ImU32 fill = idle ? pal::kText3 : (colors && colors[i] ? colors[i] : pal::kFill);
            dl->AddRectFilled(a + Px(2, 2), b - Px(2, 2), Cl(fill), Px(4));
            text = idle ? pal::kCard : pal::kOnLight;
        } else {
            if (ac) dl->AddRectFilled(a + Px(2, 2), b - Px(2, 2), Cl(pal::kActive), Px(4));
            else if (hv) dl->AddRectFilled(a + Px(2, 2), b - Px(2, 2), Cl(pal::kHover), Px(4));
            if (i > 0 && i - 1 != sel) dl->AddLine(ImVec2(x, p0.y + Px(7)), ImVec2(x, p0.y + h - Px(7)), Cl(pal::kDivider), Thin());
        }
        TxtCentered(dl, ImVec2(x + w * 0.5f, p0.y + h * 0.5f), FontRole::Display, 12, text, labels[i]);
        ImGui::PopID();
        x += w;
    }
    return clicked;
}

// A row with an enum field as a segmented control (wide: label 0-92, control 100-446).
void EnumRow(Edits& e, Config& c, const EnumField* f, const ImU32* colors = nullptr, const char* idleReason = nullptr, bool wide = false) {
    if (!f) return;
    const bool idle = idleReason != nullptr;
    const bool changed = IsChanged(c, *f);
    ImGui::PushID(f->section);
    ImGui::PushID(f->key);
    const ImVec2 o = RowBegin();
    bool hov = false;
    Label(o, LabelOf(*f), idle, changed, hov, wide ? 92.0f : 188.0f);
    ImGui::SetCursorScreenPos(o + Px(wide ? 100.0f : 196.0f, 2));
    const char* labels[8] = {};
    for (int i = 0; i < f->count && i < 8; ++i) labels[i] = OptionOf(*f, i);
    const int sel = EnumIndex(c, *f);
    const int k = Seg(labels, f->count, sel, wide ? 346.0f : 250.0f, colors, idle, &hov);
    if (k >= 0 && k != sel) {
        f->set(c, f->values[k]);
        e.save = true;
    }
    const int d = f->get(Defaults());
    int di = 0;
    for (int i = 0; i < f->count; ++i)
        if (f->values[i] == d) di = i;
    if (BeginMenuPopup("##ctx")) {
        char item[192];
        std::snprintf(item, sizeof(item), Tr("Restaurar padrão (%s)", "Restore default (%s)"), OptionOf(*f, di));
        if (ImGui::MenuItem(item, nullptr, false, changed)) {
            f->set(c, d);
            e.save = true;
        }
        EndMenuPopup();
    }
    if (hov && !ImGui::IsPopupOpen("##ctx")) {
        char footer[320], lead[400] = "";
        std::snprintf(footer, sizeof(footer), Tr("Padrão: %s · [%s] %s%s", "Default: %s · [%s] %s%s"), OptionOf(*f, di), f->section, f->key,
                      changed ? Tr(" · Alterado", " · Changed") : "");
        if (idle) NoEffectLead(lead, sizeof(lead), idleReason);
        // (an option under the mouse whose own text exists: that text alone - the user, 2026-11-17: "Na descrição do water look, deixa
        // só a descrição do legacy no legacy e do newest no newest"; over the label, the whole one)
        const char* optionTip = nullptr;
        if (g_segHovered >= 0 && g_segHovered < f->count && !std::strcmp(f->section, "Visual") && !std::strcmp(f->key, "WaterLook")) {
            optionTip = f->values[g_segHovered] == static_cast<int>(WaterLook::Reference)
                            ? Tr("Newest: a água nova, com gotas de contorno nítido que acendem com as luzes da cena. A troca é imediata e não mexe na "
                                 "água que já está no vidro.",
                                 "Newest: the new water, with sharp-edged drops that light up with the lights of the scene. The switch is immediate and "
                                 "leaves the water already on the glass as it is.")
                            : Tr("Legacy: a água antiga, cada gota uma pequena lente desfocada. A troca é imediata e não mexe na água que já está no vidro.",
                                 "Legacy: the old water, each drop a small defocused lens. The switch is immediate and leaves the water already on the glass "
                                 "as it is.");
        }
        Tip(LabelOf(*f), optionTip ? optionTip : TipOf(*f), footer, nullptr, lead);
    }
    RowEnd(o);
    ImGui::PopID();
    ImGui::PopID();
}

// Secondary button (28 px).
bool Button2(const char* label, float width = 0.0f) {
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, Thin());
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(Px(12), (Px(28) - FontPx(FontRole::UISemibold, 15)) * 0.5f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::IsMouseHoveringRect(ImGui::GetCursorScreenPos(), ImGui::GetCursorScreenPos() + Px(width > 0 ? width : 120, 28))
                                               ? pal::kStrong
                                               : pal::kLineCard);
    FontScope font(FontRole::UISemibold, 15);
    const bool pressed = ImGui::Button(label, ImVec2(width > 0.0f ? Px(width) : 0.0f, Px(28)));
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    return pressed;
}

// Read-only bar with the slider's geometry (game rain).
void BarReadout(ImDrawList* dl, ImVec2 o, double v, double tick, ImU32 fill, const char* pill, ImU32 pillColor) {
    const ImVec2 b0 = o + Px(196, 4), b1 = o + Px(366, 28);
    const float g = ImGui::GetStyle().GrabMinSize, pad = 2.0f;
    const float x0 = b0.x + pad + g * 0.5f, x1 = b1.x - pad - g * 0.5f, yc = std::floor((b0.y + b1.y) * 0.5f);
    auto X = [&](double val) { return x0 + static_cast<float>(std::clamp(val, 0.0, 1.0)) * (x1 - x0); };
    dl->AddRectFilled(ImVec2(x0, yc - Px(2)), ImVec2(x1, yc + Px(2)), Cl(pal::kTrack), Px(2));
    if (v > 0.0) dl->AddRectFilled(ImVec2(x0, yc - Px(2)), ImVec2(X(v), yc + Px(2)), Cl(fill), Px(2));
    if (tick >= 0.0) dl->AddRectFilled(ImVec2(X(tick) - Px(1), yc - Px(5)), ImVec2(X(tick) + Px(1), yc + Px(5)), Cl(pal::kFill));
    const ImVec2 pmin = o + Px(374, 4), pmax = o + Px(446, 28);
    dl->AddRectFilled(pmin, pmax, Cl(pal::kControl), Px(6));
    dl->AddRect(pmin, pmax, Cl(pal::kLineCard), Px(6), Thin());
    TxtRight(dl, ImVec2(pmax.x - Px(8), pmin.y + (Px(24) - FontPx(FontRole::Num, 15)) * 0.5f), FontRole::Num, 15, pillColor, pill);
}

// Wrapped text block in a card (descriptions).
void TextBlock(const char* text, float h, ImU32 col = pal::kText2, float size = 14.0f) {
    const ImVec2 o = RowBegin();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddText(FontOf(FontRole::UI), FontPx(FontRole::UI, size), ImFloor(o + Px(0, 4)), Cl(col), text, nullptr, Px(kContentW));
    RowEnd(o, h);
}

// ---------------------------------------------------------------------------------------------------------------------
// Live state (of the settings the rain runs with: Plugin::ActiveConfig)

void ReadLive(Plugin& p, Live& L) {
    const Config& c = p.ActiveConfig();
    const RuntimeStats& s = p.Stats();
    const auto& t = p.LastTelemetry();
    const char* hotkey = HotkeyText(p.MutableConfig());

    // Rain
    Factor& r = L.rain;
    L.hasTarget = false;
    if (!c.enabled || !c.rainSimulation) {
        r.chip = Chip::Off;
        r.color = pal::kStrong;
        std::snprintf(r.phrase, sizeof(r.phrase), "%s", !c.enabled ? Tr("Mod desligado", "Mod disabled") : Tr("Água desligada", "Water disabled"));
        std::snprintf(r.tip, sizeof(r.tip), "%s",
                      !c.enabled ? Tr("O mod está desligado.", "The mod is disabled.")
                                 : Tr("A água no vidro está desligada (CHUVA › Água no vidro).", "Water on the glass is disabled (RAIN › Water on the glass)."));
        L.target = 0.0;
        L.hasTarget = true;
    } else if (s.rainSource == "override") {
        r.chip = Chip::Test;
        r.color = pal::kText2;
        std::snprintf(r.phrase, sizeof(r.phrase), "%s", Tr("Controlada pelo teste", "Controlled by test"));
        std::snprintf(r.tip, sizeof(r.tip), "%s", ChipMeaning(Chip::Test));
    } else if (s.rainSource == "game") {
        r.chip = Chip::Auto;
        r.color = pal::kAuto;
        std::snprintf(r.phrase, sizeof(r.phrase), "%s", Tr("Segue o clima do jogo", "Following the game"));
        std::snprintf(r.tip, sizeof(r.tip),
                      Tr("Automático: a intensidade acompanha a chuva do jogo (%s) e se ajusta sozinha em cerca de %s s. Os períodos de "
                         "chuva forte chegam ao vidro sem nenhum ajuste no painel.",
                         "Automatic: the intensity follows the game's rain (%s) and adjusts by itself over about %s s. Heavy spells "
                         "reach the glass without any change in the panel."),
                      s.gameRainIntensity < 0 ? "\xE2\x80\x94" : Num(s.gameRainIntensity, 2), Num(c.rainTransition, 0));
        if (s.gameRainIntensity >= 0) {
            L.target = s.gameRainIntensity;
            L.hasTarget = true;
        }
    } else if (c.rainSource == RainSource::Manual) {
        r.chip = Chip::Manual;
        r.color = pal::kManual;
        std::snprintf(r.phrase, sizeof(r.phrase), "%s", Tr("Definida no painel", "Set in the panel"));
        std::snprintf(r.tip, sizeof(r.tip),
                      Tr("Manual: a chuva permanece em %s, independentemente do clima do jogo.", "Manual: the rain stays at %s regardless of the game's weather."),
                      Num(c.intensity, 2));
        L.target = c.intensity;
        L.hasTarget = true;
    } else if (s.rainSource == "n/a") {
        r.chip = Chip::NoData;
        r.color = pal::kStrong;
        std::snprintf(r.phrase, sizeof(r.phrase), "%s", Tr("Aguardando o jogo", "Waiting for the game"));
        std::snprintf(r.tip, sizeof(r.tip), "%s", Tr("Ainda não há leitura do jogo (menu ou carregamento).", "No reading from the game yet (menu or loading)."));
    } else {
        r.chip = Chip::Reserve;
        r.color = pal::kManual;
        std::snprintf(r.phrase, sizeof(r.phrase), "%s", Tr("Clima do jogo não lido", "Game weather unreadable"));
        std::snprintf(r.tip, sizeof(r.tip),
                      Tr("A fonte é o jogo, mas a chuva do jogo não pôde ser lida (menu, carregamento ou versão diferente do jogo). "
                         "Usando a intensidade do painel (%s).",
                         "The source is the game, but its rain could not be read (menu, loading or a different game version). "
                         "Using the panel intensity (%s)."),
                      Num(c.intensity, 2));
        L.target = c.intensity;
        L.hasTarget = true;
    }
    r.lit = r.chip != Chip::Off && r.chip != Chip::NoData && s.rainIntensity > 0.01;
    std::snprintf(r.value, sizeof(r.value), "%s, %s", Num(s.rainIntensity, 2), Zone(s.rainIntensity));

    // Cover
    Factor& cv = L.cover;
    const int coverPct = static_cast<int>(std::lround(std::clamp(s.coverFactor, 0.0, 1.0) * 100.0));
    cv.color = pal::kAuto;
    cv.lit = false;
    if (!c.coverDetection || s.coverSource == "none") {
        cv.chip = Chip::Off;
        std::snprintf(cv.phrase, sizeof(cv.phrase), "%s", Tr("Detecção desligada", "Detection off"));
        std::snprintf(cv.tip, sizeof(cv.tip), "%s",
                      Tr("Com a detecção desligada, a chuva cai mesmo sob pontes e em túneis.", "With detection off, rain falls even under bridges and in tunnels."));
    } else if (s.coverSource == "override") {
        cv.chip = Chip::Test;
        cv.color = pal::kText2;
        cv.lit = s.coverFactor >= 0.5;
        std::snprintf(cv.phrase, sizeof(cv.phrase), "%s", Tr("Controlada pelo teste", "Controlled by test"));
        std::snprintf(cv.tip, sizeof(cv.tip), "%s", ChipMeaning(Chip::Test));
    } else {
        cv.chip = Chip::Auto;
        if (s.coverSource == "depth: covered") {
            cv.lit = true;
            std::snprintf(cv.phrase, sizeof(cv.phrase), Tr("Coberto (ponte ou túnel), %d %%", "Covered (bridge or tunnel), %d %%"), coverPct);
        } else if (s.coverSource == "game area") {
            cv.lit = true;
            std::snprintf(cv.phrase, sizeof(cv.phrase), Tr("Área sem chuva no jogo, %d %%", "No-rain area in the game, %d %%"), coverPct);
        } else if (s.coverSource == "depth: open sky") {
            std::snprintf(cv.phrase, sizeof(cv.phrase), "%s", Tr("Céu aberto", "Open sky"));
        } else if (s.coverSource == "depth: no view") {
            std::snprintf(cv.phrase, sizeof(cv.phrase), "%s", Tr("Sem visão do céu (mantém a última leitura)", "No view of the sky (keeping the last reading)"));
        } else {
            cv.chip = Chip::NoData;
            std::snprintf(cv.phrase, sizeof(cv.phrase), "\xE2\x80\x94");
        }
        std::snprintf(cv.tip, sizeof(cv.tip), "%s",
                      Tr("Automático: o mod identifica estruturas acima do caminhão e considera a chuva que o jogo deixa chegar até ele. "
                         "Sob cobertura, novas gotas deixam de cair, e a água que já está no vidro permanece.",
                         "Automatic: the mod detects structures above the truck and takes into account the rain the game lets reach it. "
                         "Under cover no new drops fall, and the water already on the glass stays."));
    }
    std::snprintf(cv.value, sizeof(cv.value), "%d %%, %s", coverPct, s.coverFactor >= 0.5 ? Tr("coberto", "covered") : Tr("céu aberto", "open sky"));

    // Wipers
    Factor& w = L.wipers;
    const char* who = WiperWho(s.wiperDrive);
    const char* speed = WiperSpeedName(c.wiperSpeed);
    w.lit = false;
    w.color = pal::kAuto;
    if (c.wiperSource == WiperSource::Off) {
        w.chip = Chip::Off;
        std::snprintf(w.phrase, sizeof(w.phrase), "%s", Tr("Desligados pelo mod", "Disabled by the mod"));
        std::snprintf(w.tip, sizeof(w.tip), "%s",
                      Tr("Os limpadores estão desligados no mod; nada remove a água do vidro.", "Wipers are disabled in the mod; nothing clears the water from the glass."));
        std::snprintf(w.value, sizeof(w.value), "%s", Tr("Desligados", "Off"));
    } else if (c.wiperSource == WiperSource::Manual) {
        w.chip = Chip::Manual;
        w.color = pal::kManual;
        w.lit = true;
        std::snprintf(w.phrase, sizeof(w.phrase), Tr("Sempre ligados, %s", "Always on, %s"), speed);
        std::snprintf(w.tip, sizeof(w.tip),
                      Tr("Manual: as palhetas simuladas funcionam sem parar, em velocidade %s, independentemente do jogo.",
                         "Manual: the simulated blades run continuously at %s speed, independently of the game."),
                      speed);
        std::snprintf(w.value, sizeof(w.value), Tr("Manual, %s", "Manual, %s"), speed);
    } else if (s.gameWiperMode > 0) {
        w.chip = Chip::Auto;
        w.lit = true;
        std::snprintf(w.phrase, sizeof(w.phrase), "%s, %s", WiperModeName(s.gameWiperMode), who);
        std::snprintf(w.tip, sizeof(w.tip),
                      Tr("Automático: os limpadores acompanham a alavanca do jogo (%s). A água é removida pelas %s.%s",
                         "Automatic: the wipers follow the in-game stalk (%s). Water is cleared by %s.%s"),
                      WiperModeName(s.gameWiperMode), who,
                      s.wiperArmsFromGame ? Tr(" Os braços foram ajustados às palhetas do próprio jogo.", " The arms were fitted to the game's own blades.") : "");
        std::snprintf(w.value, sizeof(w.value), "%s", WiperModeName(s.gameWiperMode));
    } else if (s.gameWiperMode < 0 && t.wipers) {
        w.chip = Chip::Reserve;
        w.color = pal::kManual;
        w.lit = true;
        std::snprintf(w.phrase, sizeof(w.phrase), Tr("Ligados (%s, do painel), %s", "On (%s, from the panel), %s"), speed, who);
        std::snprintf(w.tip, sizeof(w.tip),
                      Tr("Os limpadores estão ligados no jogo, mas a posição da alavanca não pôde ser lida. Usando a velocidade do painel (%s).",
                         "The wipers are on in the game, but the stalk position could not be read. Using the panel speed (%s)."),
                      speed);
        std::snprintf(w.value, sizeof(w.value), Tr("Ligados, %s", "On, %s"), speed);
    } else {
        w.chip = Chip::Auto;
        std::snprintf(w.phrase, sizeof(w.phrase), "%s", Tr("Desligados no jogo", "Off in the game"));
        std::snprintf(w.tip, sizeof(w.tip), "%s",
                      Tr("Automático: os limpadores acompanham a alavanca do jogo, que está desligada.", "Automatic: the wipers follow the in-game stalk, which is off."));
        std::snprintf(w.value, sizeof(w.value), "%s", Tr("Desligados", "Off"));
    }

    // Motion
    Factor& mv = L.motion;
    const double kmh = std::fabs(t.speed) * 3.6;
    const double air = std::hypot(s.airGlass.x, s.airGlass.y);
    mv.color = pal::kAuto;
    mv.lit = false;
    mv.chip = Chip::Auto;
    std::snprintf(mv.tip, sizeof(mv.tip), "%s",
                  Tr("Automático: velocidade, acelerações e o fluxo de ar sobre o vidro vêm da telemetria do jogo.",
                     "Automatic: speed, accelerations and the airflow over the glass come from the game's telemetry."));
    if (!t.sdkActive) {
        mv.chip = Chip::NoData;
        std::snprintf(mv.phrase, sizeof(mv.phrase), "%s", Tr("Sem telemetria do jogo", "No game telemetry"));
        std::snprintf(mv.tip, sizeof(mv.tip), "%s", Tr("Sem telemetria do jogo, não há fluxo de ar nem inércia.", "Without game telemetry there is no airflow or inertia."));
    } else if (t.paused) {
        std::snprintf(mv.phrase, sizeof(mv.phrase), "%s", Tr("Jogo pausado", "Game paused"));
    } else if (c.speedInfluence == 0.0f) {
        std::snprintf(mv.phrase, sizeof(mv.phrase), Tr("%s km/h, sem efeito (influência 0)", "%s km/h, no effect (influence 0)"), Num(kmh, 0));
    } else {
        mv.lit = std::fabs(t.speed) >= 0.3;
        std::snprintf(mv.phrase, sizeof(mv.phrase), Tr("%s km/h, ar a %s m/s%s", "%s km/h, airflow %s m/s%s"), Num(kmh, 0), Num(air, 1),
                      t.speed < -0.3 ? Tr(" (ré)", " (reverse)") : "");
    }
    std::snprintf(mv.value, sizeof(mv.value), "%s %s", Num(kmh, 0), Tr("km/h", "km/h"));

    // Wind: the game reports none; the base is the panel's, the part heavy rain adds follows the game's rain.
    Factor& wd = L.wind;
    const double wx = s.windWorld.x, wz = s.windWorld.z;
    L.windSpeed = std::hypot(wx, wz);
    L.windFrom = L.windSpeed > 0.05 ? std::fmod(std::atan2(-wx, wz) * 180.0 / IM_PI + 360.0, 360.0) : c.windDirection;
    const bool follows = c.windFollowsRain && c.stormWind > 0.0f;
    wd.chip = follows ? Chip::Auto : Chip::Manual;
    wd.color = follows ? pal::kAuto : pal::kManual;
    wd.lit = false;
    if (L.windSpeed < 0.05) {
        std::snprintf(wd.phrase, sizeof(wd.phrase), "%s", Tr("Sem vento", "No wind"));
    } else if (c.windInfluence == 0.0f) {
        std::snprintf(wd.phrase, sizeof(wd.phrase), "%s", Tr("Vento sem efeito (influência 0)", "Wind has no effect (influence 0)"));
    } else {
        wd.lit = true;
        if (follows && s.windFromRain >= 0.05)
            std::snprintf(wd.phrase, sizeof(wd.phrase), Tr("%s m/s de %s, +%s com a chuva", "%s m/s from the %s, +%s from the rain"), Num(L.windSpeed, 1),
                          CompassWord(L.windFrom), Num(s.windFromRain, 1));
        else
            std::snprintf(wd.phrase, sizeof(wd.phrase), Tr("%s m/s de %s", "%s m/s from the %s"), Num(L.windSpeed, 1), CompassWord(L.windFrom));
    }
    if (follows)
        std::snprintf(wd.tip, sizeof(wd.tip),
                      Tr("O jogo não fornece dados de vento. A base, de %s m/s vindo de %s (%s°), é definida no painel, com rajadas "
                         "aleatórias (%s). Em chuva forte (acima de 0,6), o vento se intensifica sozinho, com até %s m/s a mais na "
                         "tempestade (agora +%s m/s).",
                         "The game provides no wind data. The base wind, %s m/s from the %s (%s°), is set in the panel, with random "
                         "gusts (%s). In heavy rain (above 0.6) the wind strengthens by itself, up to %s m/s more in a storm "
                         "(currently +%s m/s)."),
                      Num(c.windSpeed, 1), CompassWord(c.windDirection), Num(c.windDirection, 0), Num(c.gustiness, 2), Num(c.stormWind, 1),
                      Num(s.windFromRain, 1));
    else
        std::snprintf(wd.tip, sizeof(wd.tip),
                      Tr("Manual: o jogo não fornece dados de vento. Este vento é simulado pelo mod, com %s m/s vindo de %s (%s°) e "
                         "rajadas aleatórias (%s). Ele só pode ser alterado pelo painel (%s).",
                         "Manual: the game provides no wind data. This wind is simulated by the mod, at %s m/s from the %s (%s°) with "
                         "random gusts (%s). It can only be changed in the panel (%s)."),
                      Num(c.windSpeed, 1), CompassWord(c.windDirection), Num(c.windDirection, 0), Num(c.gustiness, 2), hotkey);
    std::snprintf(wd.value, sizeof(wd.value), "%s %s %s", Num(L.windSpeed, 1), Tr("m/s", "m/s"), CompassShort(L.windFrom));
}

// ---------------------------------------------------------------------------------------------------------------------
// Live rail

void DrawGauge(ImDrawList* dl, ImVec2 c, const Plugin& p, const Live& L) {
    const RuntimeStats& s = p.Stats();
    const Factor& f = L.rain;
    const bool off = f.chip == Chip::Off;
    const float R = Px(46), th = Px(6);
    auto ang = [](double v) { return static_cast<float>((135.0 + 270.0 * std::clamp(v, 0.0, 1.0)) * IM_PI / 180.0); };
    const double zones[] = {0.0, 0.2, 0.4, 0.62, 0.88, 1.0};
    const float gap = 1.25f * IM_PI / 180.0f;
    const double v = std::clamp(static_cast<double>(g_gauge), 0.0, 1.0);
    const bool covered = s.coverFactor >= 0.5;
    for (int z = 0; z < 5; ++z) {
        const float a0 = ang(zones[z]) + gap, a1 = ang(zones[z + 1]) - gap;
        dl->PathArcTo(c, R, a0, a1);
        dl->PathStroke(Cl(pal::kTrack), th, ImDrawFlags_AALineEnds);
        if (!off && v > zones[z]) {
            const float al = std::min(a1, ang(v));
            if (al > a0) {
                dl->PathArcTo(c, R, a0, al);
                dl->PathStroke(Cl(f.color, covered ? 0.35f : 1.0f), th, ImDrawFlags_AALineEnds);
            }
        }
    }
    for (double z : zones) {
        const float a = ang(z);
        const ImVec2 d(std::cos(a), std::sin(a));
        dl->AddLine(c + d * (R + Px(5)), c + d * (R + Px(9)), Cl(pal::kStrong), Px(1.5f));
    }
    if (L.hasTarget && !off && std::fabs(L.target - v) > 0.015) {
        const float a = ang(L.target);
        const ImVec2 d(std::cos(a), std::sin(a)), n(-d.y, d.x);
        dl->AddTriangleFilled(c + d * (R + Px(4)), c + d * (R + Px(11)) + n * Px(3.5f), c + d * (R + Px(11)) - n * Px(3.5f), Cl(f.color));
    }
    if (off) {
        TxtCentered(dl, c + Px(0, -5), FontRole::Num, 30, pal::kText3, "\xE2\x80\x94");
        return;
    }
    const char* num = Num(v, 2);
    const ImVec2 ns = TextSize(FontRole::Num, 30, num);
    Txt(dl, ImVec2(c.x - ns.x * 0.5f, c.y - Px(20)), FontRole::Num, 30, pal::kText, num);
    const char* zone = covered ? Tr("COBERTO", "COVERED") : ZoneCaps(v);
    // A zone name wider than the dial's inside (a long word in another language) shrinks to fit.
    const float zoneW = TextSize(FontRole::Display, 11, zone).x;
    const float zoneSize = zoneW > Px(72) ? 11.0f * Px(72) / zoneW : 11.0f;
    const ImVec2 zs = TextSize(FontRole::Display, zoneSize, zone);
    Txt(dl, ImVec2(c.x - zs.x * 0.5f, c.y + Px(12) + (Px(11) - Px(zoneSize)) * 0.5f), FontRole::Display, zoneSize, covered ? pal::kText : pal::kText2, zone);
    char mm[32];
    std::snprintf(mm, sizeof(mm), "%s %s", Num(s.rainRateMmH, 1), Tr("mm/h", "mm/h"));
    const ImVec2 ms = TextSize(FontRole::Display, 12, mm);
    Txt(dl, ImVec2(c.x - ms.x * 0.5f, c.y + Px(30)), FontRole::Display, 12, pal::kText3, mm);
}

struct Page {
    const char* id; // stable, for PanelPageId
    const char* labelPt;
    const char* labelEn;
    void (*draw)(Plugin&, Edits&, const Live&);
    const char* Label() const { return Tr(labelPt, labelEn); }
};
const Page& PageAt(int i);

// What keeps the water off the glass (Plugin::WaterFault), in the player's words: the panel's status line and the notice drawn
// over the game. Until 2026-11-15 neither existed - the status line read "AUTO follows the game" while no water was drawn.
const char* WaterFaultText(int reason) {
    switch (reason) {
    case Plugin::kWaterFaultOtherDevice: return Tr("Sem água: o jogo desenha por outro dispositivo.", "No water: the game draws through another device.");
    case Plugin::kWaterFaultNoDepth: return Tr("Sem água: profundidade da cena não encontrada.", "No water: scene depth not found.");
    case Plugin::kWaterFaultNoProjection: return Tr("Sem água: câmera do jogo não encontrada.", "No water: game camera not found.");
    case Plugin::kWaterFaultNoPicture: return Tr("Sem água: a imagem do jogo não pode ser usada.", "No water: the game's picture cannot be used.");
    default: return Tr("Sem água: nada para desenhar neste quadro.", "No water: nothing to draw in this frame.");
    }
}

void DrawRail(Plugin& p, const Live& L, std::uint32_t defaultTabs) {
    const Config& c = p.MutableConfig();
    const RuntimeStats& s = p.Stats();
    const auto& t = p.LastTelemetry();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(At(0, kHeadH), At(kRailW, PanelHeight()), Cl(pal::kRailTop), Px(12), ImDrawFlags_RoundBottomLeft);
    dl->AddLine(At(kRailW, kHeadH), At(kRailW, PanelHeight()), Cl(pal::kDivider), Thin());
    if (!c.enabled) ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.35f);

    // Gauge and rain text (a click opens the RAIN tab).
    ImGui::SetCursorScreenPos(At(12, 54));
    ImGui::PushID("rail.rain");
    if (ImGui::InvisibleButton("##rain", Px(264, 112))) g_page = kPageRain;
    const bool rainHover = ImGui::IsItemHovered();
    if (HoverTip()) {
        char extra[320] = "";
        if (L.hasTarget && std::fabs(L.target - g_gauge) > 0.015)
            std::snprintf(extra, sizeof(extra), Tr("Agora em %s, indo para %s em cerca de %s s.", "Now at %s, heading to %s in about %s s."), Num(g_gauge, 2),
                          Num(L.target, 2), Num(c.rainTransition, 0));
        Tip(Tr("Chuva", "Rain"), L.rain.tip, extra);
    }
    ImGui::PopID();
    if (rainHover) dl->AddRectFilled(At(8, 52), At(280, 168), Cl(pal::kWhite, 0.04f), Px(6));
    DrawGauge(dl, At(66, 112), p, L);
    Txt(dl, At(132, 58), FontRole::Display, 13, pal::kText2, Tr("CHUVA", "RAIN"));
    DrawChip(dl, At(276, 57) - ImVec2(ChipWidth(L.rain.chip), 0), L.rain.chip);
    TxtShrink(dl, At(132, 80), FontRole::UI, 15, 12.0f, pal::kText, L.rain.phrase, Px(144));
    char line[192];
    std::snprintf(line, sizeof(line), Tr("jogo: %s, %s", "game: %s, %s"), s.gameRainIntensity < 0 ? "\xE2\x80\x94" : Num(s.gameRainIntensity, 2),
                  WeatherWord(s.gameWeather));
    TxtShrink(dl, At(132, 102), FontRole::UI, 14, 11.5f, pal::kText2, line, Px(144));
    std::snprintf(line, sizeof(line), Tr("transição de %s s", "%s s transition"), Num(c.rainTransition, 0));
    Txt(dl, At(132, 122), FontRole::UI, 13, pal::kText3, line);

    // Four lamps.
    struct LampRow {
        const char* label;
        Icon icon;
        const Factor* f;
        int page;
    };
    const LampRow lamps[] = {{Tr("COBERTURA", "COVER"), Icon::Cover, &L.cover, kPageRain},
                             {Tr("LIMPADORES", "WIPERS"), Icon::Wiper, &L.wipers, kPageWipers},
                             {Tr("MOVIMENTO", "MOTION"), Icon::Motion, &L.motion, kPageWind},
                             {Tr("VENTO", "WIND"), Icon::Wind, &L.wind, kPageWind}};
    const double wiperAngle = s.wiperArms > 0 ? s.wiperAngle[0] : -1e9;
    for (int i = 0; i < 4; ++i) {
        const float y = 174.0f + 36.0f * static_cast<float>(i);
        const LampRow& lr = lamps[i];
        ImGui::PushID(i);
        ImGui::SetCursorScreenPos(At(8, y));
        if (ImGui::InvisibleButton("##lamp", Px(272, 36))) g_page = lr.page;
        if (ImGui::IsItemHovered()) dl->AddRectFilled(At(8, y), At(280, y + 36), Cl(pal::kWhite, 0.04f), Px(6));
        if (HoverTip()) Tip(lr.label, lr.f->tip, ChipMeaning(lr.f->chip));
        ImGui::PopID();
        DrawLamp(dl, lr.icon, At(14, y + 8), *lr.f, lr.icon == Icon::Wiper ? wiperAngle : -1e9);
        Txt(dl, At(42, y + 3), FontRole::Display, 12, pal::kText2, lr.label);
        DrawChip(dl, At(276, y + 1) - ImVec2(ChipWidth(lr.f->chip), 0), lr.f->chip);
        TxtShrink(dl, At(42, y + 18), FontRole::UI, 15, 12.0f, pal::kText, lr.f->phrase, Px(234));
    }
    if (!c.enabled) ImGui::PopStyleVar();

    // Status line (the first that applies).
    const ImVec2 sl = At(14, 330);
    const float ty = sl.y - FontPx(FontRole::UI, 13) * 0.5f;
    int defaultCount = 0;
    for (int i = 0; i < kDefaultTabCount; ++i) defaultCount += (defaultTabs >> i) & 1u;
    if (!c.enabled) {
        TxtShrink(dl, ImVec2(sl.x, ty), FontRole::UI, 13, 11.5f, pal::kText, Tr("Mod desligado: nada é simulado nem desenhado.", "Mod disabled: nothing is simulated or drawn."), Px(262));
    } else if (!s.lastError.empty() && s.lastError.rfind("Saving configuration", 0) != 0) {
        DrawAlert(dl, ImVec2(sl.x + Px(5), sl.y), Px(10), pal::kFault);
        ImGui::SetCursorScreenPos(At(8, 318));
        if (ImGui::InvisibleButton("##err", Px(272, 24))) g_page = kPageDiagnostics;
        if (HoverTip()) Tip(Tr("Erro", "Error"), s.lastError.c_str());
        TxtShrink(dl, ImVec2(sl.x + Px(16), ty), FontRole::UI, 13, 11.5f, pal::kFault, Tr("Erro: consulte DIAGNÓSTICO.", "Error: see DIAGNOSTICS."), Px(246));
    } else if (t.sdkActive && t.paused) {
        TxtShrink(dl, ImVec2(sl.x, ty), FontRole::UI, 13, 11.5f, pal::kText2, Tr("Jogo pausado: a água também para.", "Game paused: the water pauses too."), Px(262));
    } else if (t.sdkActive && !t.hasTruckConfig) {
        TxtShrink(dl, ImVec2(sl.x, ty), FontRole::UI, 13, 11.5f, pal::kText2, Tr("Sem caminhão: entre na cabine.", "No truck: get into the cab."), Px(262));
    } else if (!s.interiorCamera) {
        TxtShrink(dl, ImVec2(sl.x, ty), FontRole::UI, 13, 11.5f, pal::kText2,
                  Tr("A água aparece apenas na câmera interna (tecla 1).", "Water only shows in the interior camera (key 1)."), Px(262));
    } else if (p.WaterFault() != Plugin::kWaterFaultNone) {
        // (the water that should be there is not drawn: why, and the way to the page that tells more)
        DrawAlert(dl, ImVec2(sl.x + Px(5), sl.y), Px(10), pal::kFault);
        ImGui::SetCursorScreenPos(At(8, 318));
        if (ImGui::InvisibleButton("##nowater", Px(272, 24))) g_page = kPageDiagnostics;
        TxtShrink(dl, ImVec2(sl.x + Px(16), ty), FontRole::UI, 13, 10.5f, pal::kFault, WaterFaultText(p.WaterFault()), Px(246));
    } else if (defaultCount > 0) {
        char m[192];
        if (defaultCount == kDefaultTabCount) std::snprintf(m, sizeof(m), "%s", Tr("Todas as abas usam os padrões.", "All tabs are using defaults."));
        else if (defaultCount == 1) {
            int only = 0;
            for (int i = 0; i < kDefaultTabCount; ++i)
                if ((defaultTabs >> i) & 1u) only = i;
            std::snprintf(m, sizeof(m), Tr("A aba %s usa os padrões.", "The %s tab is using defaults."), PageAt(only).Label());
        } else std::snprintf(m, sizeof(m), Tr("%d abas usam os padrões.", "%d tabs are using defaults."), defaultCount);
        dl->AddCircleFilled(ImVec2(sl.x + Px(3), sl.y), Px(3), Cl(pal::kAuto));
        TxtShrink(dl, ImVec2(sl.x + Px(10), ty), FontRole::UI, 13, 11.5f, pal::kText2, m, Px(252));
    } else {
        float x = sl.x;
        const char* autoText = Tr("AUTO segue o jogo", "AUTO follows the game");
        dl->AddCircleFilled(ImVec2(x + Px(3), sl.y), Px(3), Cl(pal::kAuto));
        x += Px(10);
        Txt(dl, ImVec2(x, ty), FontRole::UI, 13, pal::kText2, autoText);
        x += TextSize(FontRole::UI, 13, autoText).x + Px(12);
        dl->AddCircleFilled(ImVec2(x + Px(3), sl.y), Px(3), Cl(pal::kManual));
        x += Px(10);
        TxtFit(dl, ImVec2(x, ty), FontRole::UI, 13, pal::kText2, Tr("MANUAL pelo painel", "MANUAL via the panel"), At(276, 0).x - x);
        ImGui::SetCursorScreenPos(At(8, 318));
        ImGui::InvisibleButton("##legend", Px(272, 24));
        if (HoverTip())
            Tip(nullptr, Tr("Ciano (AUTO): acompanha o jogo sozinho, como clima, telemetria e palhetas. Âmbar (MANUAL): definido no "
                            "painel e salvo. Sem cor: ajustes finos, como gotas, aparência e vidros, também definidos apenas aqui.",
                            "Cyan (AUTO): follows the game on its own, such as weather, telemetry and blades. Amber (MANUAL): set in "
                            "the panel and saved. Uncoloured: fine-tuning such as drops, appearance and glass, also set only here."));
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Pages

const ImU32 kOriginColors[] = {pal::kAuto, pal::kManual, 0};

void PageRain(Plugin& p, Edits& e, const Live& L) {
    Config& c = p.MutableConfig();
    const RuntimeStats& s = p.Stats();
    if (BeginCard("##card.rain.source", 0, 0, 202, Tr("FONTE DA CHUVA", "RAIN SOURCE"), L.rain.chip, nullptr, L.rain.tip)) {
        BoolRow(e, c, &C::rainSimulation);
        EnumRow(e, c, FindEnum("Weather", "RainSource"), kOriginColors);
        {
            ImGui::PushID("Rain.Game");
            const ImVec2 o = RowBegin();
            bool hov = false;
            const bool unreadable = s.gameRainIntensity < 0;
            Label(o, unreadable ? Tr("Chuva do jogo (não lida)", "Game rain (unreadable)") : Tr("Chuva do jogo", "Game rain"), false, false, hov);
            const bool manual = c.rainSource == RainSource::Manual;
            BarReadout(ImGui::GetWindowDrawList(), o, std::max(0.0, s.gameRainIntensity), s.gameRainAtVehicle, manual ? pal::kText3 : pal::kAuto,
                       unreadable ? "\xE2\x80\x94" : Num(s.gameRainIntensity, 2), manual ? pal::kText : pal::kAuto);
            if (ImGui::IsMouseHoveringRect(o + Px(196, 0), o + Px(446, 32)) && ImGui::IsWindowHovered()) hov = true;
            if (hov)
                Tip(Tr("Chuva do jogo", "Game rain"),
                    Tr("Intensidade de chuva definida pelo clima do jogo (barra) e a que efetivamente chega ao caminhão (marca branca), "
                       "que é zero em túneis e em áreas sem chuva. Com a fonte Manual, a chuva do jogo segue a intensidade abaixo.",
                       "Rain intensity set by the game's weather (bar) and the amount that actually reaches the truck (white mark), "
                       "which is zero in tunnels and no-rain areas. With the Manual source the game's rain follows the intensity below."));
            RowEnd(o);
            ImGui::PopID();
        }
        RowOpts o;
        if (c.rainSource == RainSource::Game && s.rainSource == "game") o.idle = Tr("a chuva vem do clima do jogo", "the rain comes from the game's weather");
        else o.fill = pal::kManual;
        char extra[192];
        std::snprintf(extra, sizeof(extra), Tr("Este valor corresponde a %s, cerca de %s mm/h.", "This value corresponds to %s, about %s mm/h."),
                      Zone(c.intensity), Num(sim::RainRateFromIntensity(c.intensity), 1));
        o.extraFooter = extra;
        // (moved by hand: no preset any more - the weather card shows Custom)
        const float intensityBefore = c.intensity;
        FloatRow(e, c, &C::intensity, o);
        if (c.intensity != intensityBefore && c.weatherPreset != WeatherPreset::Custom) c.weatherPreset = WeatherPreset::Custom;
        FloatRow(e, c, &C::rainTransition);
    }
    EndCard();

    // Weather: four presets that set the manual intensity - the game's rain follows it - and the game's sky (Plugin::ApplyWeatherPreset;
    // the user, 2026-11-17: the old weather control, its Auto and Custom tiles, gone). Moving the intensity by hand afterwards makes it
    // Custom (the source card above).
    Chip wchip = Chip::Manual;
    if (g_multiplayer) wchip = Chip::Multiplayer;
    else if (s.memoryReport.find("console=false") != std::string::npos) wchip = Chip::NoConsole;
    else if (c.rainSource == RainSource::Game) wchip = Chip::GameDecides;
    char weather[128];
    std::snprintf(weather, sizeof(weather), Tr("Tempo: %s", "Weather: %s"), WeatherWord(s.gameWeather));
    char weatherLine[160];
    if (c.rainSource == RainSource::Manual && c.weatherPreset == WeatherPreset::Custom)
        std::snprintf(weatherLine, sizeof(weatherLine), "%s Â· %s", Tr("PERSONALIZADO", "CUSTOM"), weather);
    else
        std::snprintf(weatherLine, sizeof(weatherLine), "%s", weather);
    if (BeginCard("##card.rain.weather", kCol2, 0, 154, Tr("CLIMA", "WEATHER"), wchip, weatherLine)) {
        const EnumField* pf = FindEnum("Weather", "WeatherPreset");
        // (the preset field's options 1..4: Clear, Cloudy, Rain, Storm - 0 Auto and 5 Custom are no tiles)
        const char* tips[4] = {
            Tr("Céu limpo, sem chuva: a intensidade vai a 0 e a chuva do jogo junto.", "Clear sky, no rain: the intensity goes to 0 and the game's rain with it."),
            Tr("Céu nublado, sem chuva: a intensidade vai a 0 e a chuva do jogo junto.", "Overcast sky, no rain: the intensity goes to 0 and the game's rain with it."),
            Tr("Chuva moderada: a intensidade vai a 0,50 e a chuva do jogo acompanha; cada clique sorteia um céu de chuva.",
               "Moderate rain: the intensity goes to 0.50 and the game's rain follows it; each click draws a rain sky at random."),
            Tr("Tempestade: a intensidade vai a 1,00 e a chuva do jogo acompanha; cada clique sorteia um céu de chuva.",
               "Storm: the intensity goes to 1.00 and the game's rain follows it; each click draws a rain sky at random.")};
        const ImVec2 o = RowBegin();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        for (int k = 0; k < 4 && pf; ++k) {
            const int i = k + 1;
            const ImVec2 tmin = o + Px(229.0f * static_cast<float>(k % 2), 2.0f + 42.0f * static_cast<float>(k / 2));
            ImGui::PushID(i);
            ImGui::SetCursorScreenPos(tmin);
            if (ImGui::InvisibleButton("##tile", Px(221, 34))) {
                p.ApplyWeatherPreset(static_cast<WeatherPreset>(pf->values[i]));
                g_savedAt = ImGui::GetTime();
                g_saveOk = true;
            }
            const bool hv = ImGui::IsItemHovered();
            const bool chosen = c.rainSource == RainSource::Manual && static_cast<int>(c.weatherPreset) == pf->values[i];
            const ImVec2 tmax = tmin + Px(221, 34);
            dl->AddRectFilled(tmin, tmax, Cl(hv || chosen ? pal::kHover : pal::kControl), Px(6));
            if (chosen) dl->AddRect(tmin, tmax, Cl(pal::kManual), Px(6), Px(1.5f));
            else dl->AddRect(tmin, tmax, Cl(pal::kLineCard), Px(6), Thin());
            const ImU32 fg = hv || chosen ? pal::kText : pal::kText2;
            DrawWeatherIcon(dl, i, tmin + Px(10, 7), fg);
            TxtFit(dl, ImVec2(tmin.x + Px(38), tmin.y + (Px(34) - FontPx(FontRole::Display, 12)) * 0.5f), FontRole::Display, 12, fg, OptionOf(*pf, i), Px(172));
            if (HoverTip())
                Tip(OptionOf(*pf, i), tips[k], g_multiplayer ? Tr("No TruckersMP, nenhum comando é enviado ao jogo.", "In TruckersMP no command is sent to the game.") : nullptr);
            ImGui::PopID();
        }
        RowEnd(o, 80);
    }
    EndCard();

    char cover[128];
    std::snprintf(cover, sizeof(cover), "%s, %d %%", s.coverFactor >= 0.5 ? Tr("coberto", "covered") : Tr("céu aberto", "open sky"),
                  static_cast<int>(std::lround(std::clamp(s.coverFactor, 0.0, 1.0) * 100.0)));
    if (BeginCard("##card.rain.cover", kCol2, 164, 106, Tr("COBERTURA", "COVER"), L.cover.chip, c.coverDetection ? cover : nullptr, L.cover.tip)) {
        BoolRow(e, c, &C::coverDetection, Tone::Auto);
        RowOpts o;
        if (!c.coverDetection) o.idle = Tr("a detecção de cobertura está desligada", "cover detection is off");
        FloatRow(e, c, &C::coverDepthThreshold, o);
    }
    EndCard();
}

// ---- GRAPHICS page: every setting about how the water is drawn, how heavy it is and which windows get it ------------------
// Sub-tabs under the header (session state). Cards sit kGfxTop lower than usual to leave room for the strip.
int g_gfxTab = kGfxRain;
constexpr float kGfxTop = 34.0f;

const char* GfxTabLabel(int t) {
    switch (t) {
    case kGfxRain: return Tr("CHUVA", "RAIN");
    case kGfxQuality: return Tr("QUALIDADE", "QUALITY");
    default: return Tr("JANELAS", "WINDOWS");
    }
}

void GfxTabStrip(Config& c) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::SetCursorPos(Px(16, 12));
    const ImVec2 o = ImGui::GetCursorScreenPos();
    float x = o.x;
    const float y = o.y;
    for (int t = 0; t < kGfxTabCount; ++t) {
        const char* label = GfxTabLabel(t);
        const float tw = TextSize(FontRole::Display, 13, label).x, w = tw + Px(28);
        ImGui::PushID(t);
        ImGui::SetCursorScreenPos(ImVec2(x, y));
        if (ImGui::InvisibleButton("##gfxtab", ImVec2(w, Px(26)))) g_gfxTab = t;
        const bool hv = ImGui::IsItemHovered(), active = g_gfxTab == t;
        ImGui::PopID();
        const ImVec2 a(x, y), b(x + w, y + Px(26));
        if (active) {
            dl->AddRectFilled(a, b, Cl(pal::kControl), Px(6));
            dl->AddRect(a, b, Cl(pal::kLineCard), Px(6), Thin());
        } else if (hv) {
            dl->AddRectFilled(a, b, Cl(pal::kWhite, 0.04f), Px(6));
        }
        Txt(dl, ImVec2(x + Px(14), y + Px(13) - FontPx(FontRole::Display, 13) * 0.5f), FontRole::Display, 13, active || hv ? pal::kText : pal::kText2, label);
        if (CountChangedOnGraphicsTab(c, t) > 0) dl->AddCircleFilled(ImVec2(x + w - Px(8), y + Px(8)), Px(2), Cl(pal::kText2));
        x += w + Px(4);
    }
}

void PageGraphics(Plugin& p, Edits& e, const Live&) {
    Config& c = p.MutableConfig();
    GfxTabStrip(c);
    const float T = kGfxTop;
    switch (g_gfxTab) {
    case kGfxRain:
        // The water look first: Newest (the new water) or Legacy (the old one). The user, 2026-11-16: "escolher entre a nova chuva:
        // Newest ou a Legacy que é a antiga".
        if (BeginCard("##card.gfx.rain", 0, T, 234, Tr("CHUVA NO VIDRO", "RAIN ON THE GLASS"))) {
            EnumRow(e, c, FindEnum("Visual", "WaterLook"));
            for (auto m : {&C::refraction, &C::distortion, &C::reflection, &C::specular, &C::lensBlur}) FloatRow(e, c, m);
        }
        EndCard();
        if (BeginCard("##card.gfx.surface", kCol2, T, 170, Tr("SUPERFÍCIE, BORDA E FOCO", "SURFACE, EDGE AND FOCUS"))) {
            for (auto m : {&C::waterSmoothness, &C::edgeSoftness, &C::nightGlare, &C::focusBlur}) FloatRow(e, c, m);
        }
        EndCard();
        // The water the vehicle ahead throws (src/simulation/follow_spray.h): on or off and how much, here with the look.
        if (BeginCard("##card.gfx.spray", kCol2, T + 178, 74, Tr("SPRAY DOS VEÍCULOS", "VEHICLE SPRAY"))) {
            RowOpts o;
            if (c.vehicleSpray <= 0.0f) o.idle = Tr("desligado", "off");
            else if (c.waterLook != WaterLook::Reference) o.idle = Tr("só na aparência nova da chuva", "new rain look only");
            FloatRow(e, c, &C::vehicleSpray, o);
        }
        EndCard();
        break;
    case kGfxQuality:
        if (BeginCard("##card.gfx.quality", 0, T, 178, Tr("QUALIDADE", "QUALITY"), c.dynamicQuality ? Chip::Auto : Chip::None, nullptr,
                      Tr("Automático: a qualidade é ajustada conforme o custo de GPU medido.", "Automatic: quality adjusts to the measured GPU cost."))) {
            EnumRow(e, c, FindEnum("Visual", "Quality"), nullptr, nullptr, true);
            BoolRow(e, c, &C::dynamicQuality, Tone::Auto);
            RowOpts o;
            if (!c.dynamicQuality) o.idle = Tr("a qualidade automática está desligada", "automatic quality is off");
            FloatRow(e, c, &C::gpuBudgetMs, o);
            TextBlock(Tr("Ultra e Experimental dão preferência à aparência sobre o desempenho (o Experimental ainda mais).",
                         "Ultra and Experimental favour looks over performance (Experimental the most)."),
                      44, pal::kText3, 13.0f);
        }
        EndCard();
        if (BeginCard("##card.gfx.compose", kCol2, T, 74, Tr("COMPOSIÇÃO", "COMPOSITING"), Chip::Expert)) {
            EnumRow(e, c, FindEnum("Advanced", "InjectionPoint"));
        }
        EndCard();
        break;
    default:
        if (BeginCard("##card.gfx.windows", 0, T, 138, Tr("JANELAS COM ÁGUA", "WINDOWS WITH WATER"))) {
            BoolRow(e, c, &C::sideWindows, Tone::Neutral,
                    c.sideWindows && !(c.autoCalibrate && c.useGameGlass) ? Tr("requer a calibração automática e o vidro do jogo", "requires automatic calibration and the game's glass")
                                                                          : nullptr);
            BoolRow(e, c, &C::otherWindows);
            // A bus's passenger windows (off by default): their water costs GPU time; off, the game's own drops show there.
            BoolRow(e, c, &C::busPassengerWindows, Tone::Neutral,
                    c.busPassengerWindows && !c.otherWindows ? Tr("requer \"Teto e janelas inferiores\"", "requires \"Roof and lower windows\"") : nullptr);
        }
        EndCard();
        if (BeginCard("##card.gfx.gameglass", kCol2, T, 138, Tr("VIDRO DO JOGO", "THE GAME'S GLASS"))) {
            BoolRow(e, c, &C::useGameGlass);
            EnumRow(e, c, FindEnum("Glass", "GameDrops"));
            RowOpts o;
            if (c.useGameGlass) o.idle = Tr("o vidro do jogo está em uso", "the game's glass is in use");
            if (c.cabinDepth <= 0.0f) {
                o.pill = Tr("DESL.", "OFF");
                o.pillColor = pal::kText3;
            }
            FloatRow(e, c, &C::cabinDepth, o);
        }
        EndCard();
        if (BeginCard("##card.gfx.windowsnote", 0, T + 148, 74, Tr("O PARA-BRISA", "THE WINDSHIELD"))) {
            TextBlock(Tr("O para-brisa sempre recebe água. Os interruptores acima ligam ou desligam as outras janelas.",
                         "The windshield always gets water. The switches above turn the other windows on or off."),
                      32, pal::kText3, 13.0f);
        }
        EndCard();
        break;
    }
}

void SeedRow(Edits& e, Config& c) {
    ImGui::PushID("Rain.RandomSeed");
    const ImVec2 o = RowBegin();
    bool hov = false;
    const bool isAuto = c.randomSeed.empty() || IEquals(c.randomSeed, "Auto");
    const bool changed = !IEquals(c.randomSeed, Defaults().randomSeed);
    Label(o, Tr("Semente da chuva", "Rain seed"), false, changed, hov);
    ImGui::SetCursorScreenPos(o + Px(196, 2));
    const char* labels[] = {Tr("AUTO", "AUTO"), Tr("FIXA", "FIXED")};
    const int k = Seg(labels, 2, isAuto ? 0 : 1, 130, nullptr, false, &hov);
    if (k == 0 && !isAuto) {
        c.randomSeed = "Auto";
        e.save = true;
    } else if (k == 1 && isAuto) {
        c.randomSeed = "12345";
        e.save = true;
    }
    if (!isAuto) {
        std::uint32_t v = static_cast<std::uint32_t>(std::strtoul(c.randomSeed.c_str(), nullptr, 10));
        ImGui::SetCursorScreenPos(o + Px(336, 2));
        FontScope font(FontRole::Num, 15);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(Px(8), (Px(28) - ImGui::GetFontSize()) * 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, Thin());
        ImGui::PushStyleColor(ImGuiCol_Border, pal::kLineCard);
        ImGui::SetNextItemWidth(Px(110));
        ImGui::InputScalar("##n", ImGuiDataType_U32, &v, nullptr, nullptr, "%u");
        if (HoverTip()) hov = true;
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            c.randomSeed = std::to_string(v);
            e.save = true;
        }
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
    }
    if (hov)
        Tip(Tr("Semente da chuva", "Rain seed"),
            Tr("Auto: o padrão das gotas muda a cada sessão. Fixa: o mesmo número reproduz sempre o mesmo padrão, o que é útil para "
               "testes e comparações. Vale a partir da próxima vez que o jogo abrir.",
               "Auto: the drop pattern changes every session. Fixed: the same number always reproduces the same pattern, which is "
               "useful for tests and comparisons. Takes effect the next time the game starts."),
            Tr("Padrão: Auto · [Rain] RandomSeed", "Default: Auto · [Rain] RandomSeed"));
    RowEnd(o);
    ImGui::PopID();
}

void PageWater(Plugin& p, Edits& e, const Live&) {
    Config& c = p.MutableConfig();
    if (BeginCard("##card.water.drops", 0, 0, 234, Tr("GOTAS", "DROPS"))) {
        for (auto m : {&C::dropDensity, &C::dropSize, &C::smallDroplets, &C::impactMarks, &C::trailDroplets}) FloatRow(e, c, m);
        SeedRow(e, c);
    }
    EndCard();
    if (BeginCard("##card.water.dry", kCol2, 180, 106, Tr("SECAGEM", "DRYING"))) {
        for (auto m : {&C::trailLifetime, &C::evaporation}) FloatRow(e, c, m);
    }
    EndCard();
    if (BeginCard("##card.water.glass", kCol2, 0, 170, Tr("COMPORTAMENTO NO VIDRO", "BEHAVIOUR ON GLASS"))) {
        for (auto m : {&C::gravity, &C::adhesion, &C::surfaceTension, &C::waterAccumulation}) FloatRow(e, c, m);
    }
    EndCard();
}

// Compass (76 x 76 at the cursor): where the wind comes from, drag to choose.
void Compass(Edits& e, Config& c, const Live& L) {
    const ImVec2 o = ImGui::GetCursorScreenPos();
    const float box = Px(76);
    const ImVec2 cc = o + ImVec2(box * 0.5f, box * 0.5f);
    const float R = Px(34);
    ImGui::InvisibleButton("##compass", ImVec2(box, box));
    const bool hv = ImGui::IsItemHovered(), ac = ImGui::IsItemActive();
    if (ImGui::IsItemActivated()) g_compassStart = c.windDirection;
    if (ac) {
        const ImVec2 d = ImGui::GetIO().MousePos - cc;
        if (d.x * d.x + d.y * d.y > Px(4) * Px(4)) {
            double b = std::fmod(std::atan2(d.x, -d.y) * 180.0 / IM_PI + 360.0, 360.0);
            const double stepDeg = ImGui::GetIO().KeyShift ? 15.0 : 1.0;
            b = std::fmod(std::round(b / stepDeg) * stepDeg, 360.0);
            c.windDirection = static_cast<float>(b);
        }
    }
    if (ImGui::IsItemDeactivated() && c.windDirection != g_compassStart) e.save = true;
    if (HoverTip())
        Tip(Tr("Direção do vento", "Wind direction"),
            Tr("Arraste para definir de onde vem o vento. Com Shift, em passos de 15°.", "Drag to set where the wind comes from. Hold Shift for 15° steps."));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    auto P = [&](double bDeg, float r) {
        const float b = static_cast<float>(bDeg * IM_PI / 180.0);
        return cc + ImVec2(std::sin(b), -std::cos(b)) * r;
    };
    dl->AddCircle(cc, R, Cl(hv || ac ? pal::kText2 : pal::kStrong), 0, Px(1.5f));
    for (int i = 0; i < 12; ++i) dl->AddLine(P(i * 30.0, R - Px(5)), P(i * 30.0, R), Cl(pal::kText3), Thin());
    const char* letters[] = {Tr("N", "N"), Tr("L", "E"), Tr("S", "S"), Tr("O", "W")};
    for (int i = 0; i < 4; ++i) TxtCentered(dl, P(i * 90.0, R - Px(13)), FontRole::Display, 10, i == 0 ? pal::kText : pal::kText2, letters[i]);
    const ImU32 col = L.wind.color;
    const double g = 18.0 * c.gustiness;
    if (g > 0.5) {
        const float a0 = static_cast<float>((c.windDirection - g - 90.0) * IM_PI / 180.0), a1 = static_cast<float>((c.windDirection + g - 90.0) * IM_PI / 180.0);
        dl->PathArcTo(cc, R, a0, a1);
        dl->PathStroke(Cl(col, 0.30f), Px(4));
    }
    if (L.windSpeed > 0.05) dl->AddLine(P(L.windFrom, R - Px(3)), P(L.windFrom, R - Px(16)), Cl(col, 0.5f), Thin());
    // The wind enters from its direction: arrow from the ring towards the centre.
    const ImVec2 tail = P(c.windDirection, R - Px(7)), tip = P(c.windDirection, Px(9));
    dl->AddLine(tail, tip, Cl(col), Px(2.5f));
    const ImVec2 d = (tip - tail) * (1.0f / std::max(1.0f, std::sqrt(ImLengthSqr(tip - tail)))), n(-d.y, d.x);
    dl->AddTriangleFilled(tip + d * Px(2), tip - d * Px(6) + n * Px(4), tip - d * Px(6) - n * Px(4), Cl(col));
    dl->AddCircleFilled(P(c.windDirection, R), Px(5), Cl(col));
    dl->AddCircle(P(c.windDirection, R), Px(6), Cl(pal::kCard), 0, Px(2));
}

void PageWind(Plugin& p, Edits& e, const Live& L) {
    Config& c = p.MutableConfig();
    const RuntimeStats& s = p.Stats();
    const auto& t = p.LastTelemetry();
    if (BeginCard("##card.wind.mod", 0, 0, 282, Tr("VENTO DO MOD", "MOD WIND"), L.wind.chip, nullptr, L.wind.tip)) {
        const ImVec2 o = RowBegin();
        ImGui::SetCursorScreenPos(o + Px(0, 2));
        Compass(e, c, L);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        Txt(dl, o + Px(96, 6), FontRole::Display, 11, pal::kText2, Tr("AGORA", "NOW"));
        char line[224];
        std::snprintf(line, sizeof(line), Tr("%s m/s de %s", "%s m/s from the %s"), Num(L.windSpeed, 1), CompassWord(L.windFrom));
        Txt(dl, o + Px(96, 22), FontRole::UI, 17, pal::kText, line);
        if (c.windFollowsRain)
            std::snprintf(line, sizeof(line), Tr("base de %s m/s + %s m/s da chuva", "base %s m/s + %s m/s from the rain"), Num(c.windSpeed, 1),
                          Num(s.windFromRain, 1));
        else
            std::snprintf(line, sizeof(line), Tr("base de %s m/s (sem acompanhar a chuva)", "base %s m/s (not following the rain)"), Num(c.windSpeed, 1));
        TxtFit(dl, o + Px(96, 46), FontRole::UI, 14, pal::kText2, line, Px(350));
        std::snprintf(line, sizeof(line), Tr("rajadas de até ±%s°, direção média de %s°", "gusts up to ±%s°, mean direction %s°"), Num(18.0 * c.gustiness, 0),
                      Num(c.windDirection, 0));
        TxtFit(dl, o + Px(96, 64), FontRole::UI, 13, pal::kText3, line, Px(350));
        RowEnd(o, 80);
        FloatRow(e, c, &C::windSpeed);
        FloatRow(e, c, &C::windDirection);
        FloatRow(e, c, &C::gustiness);
        BoolRow(e, c, &C::windFollowsRain, Tone::Auto);
        RowOpts so;
        if (!c.windFollowsRain) so.idle = Tr("\"Acompanhar a chuva\" está desligado", "\"Follow the rain\" is off");
        so.fill = c.windFollowsRain ? pal::kAuto : 0;
        FloatRow(e, c, &C::stormWind, so);
    }
    EndCard();

    if (BeginCard("##card.wind.truck", kCol2, 0, 178, Tr("MOVIMENTO DO CAMINHÃO", "TRUCK MOTION"), L.motion.chip, nullptr, L.motion.tip)) {
        const ImVec2 o = RowBegin();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const double kmh = std::fabs(t.speed) * 3.6, air = std::hypot(s.airGlass.x, s.airGlass.y);
        const double horiz = std::hypot(s.rainRelative.x, s.rainRelative.z);
        const double rainDeg = std::atan2(horiz, std::fabs(s.rainRelative.y)) * 180.0 / IM_PI;
        struct TileData {
            const char* label;
            const char* value;
            const char* unit;
        };
        const TileData tiles[] = {{Tr("VELOCIDADE", "SPEED"), Num(kmh, 0), Tr("km/h", "km/h")},
                                  {Tr("AR NO VIDRO", "AIRFLOW"), Num(air, 1), Tr("m/s", "m/s")},
                                  {Tr("ÂNGULO DA CHUVA", "RAIN ANGLE"), Num(rainDeg, 0), Tr("° da vertical", "° from vertical")}};
        for (int i = 0; i < 3; ++i) {
            const ImVec2 a = o + Px(151.0f * static_cast<float>(i), 0), b = a + Px(143, 64);
            dl->AddRectFilled(a, b, Cl(pal::kControl), Px(6));
            dl->AddRectFilled(a + Px(0, 8), ImVec2(a.x + Px(2), b.y - Px(8)), Cl(t.sdkActive ? pal::kAuto : pal::kStrong));
            Txt(dl, a + Px(12, 8), FontRole::Display, 11, pal::kText2, tiles[i].label);
            const char* value = t.sdkActive ? tiles[i].value : "\xE2\x80\x94";
            Txt(dl, a + Px(12, 26), FontRole::Num, 24, pal::kText, value);
            const float vw = TextSize(FontRole::Num, 24, value).x;
            Txt(dl, a + Px(12, 0) + ImVec2(vw + Px(4), Px(26) + FontPx(FontRole::Num, 24) - FontPx(FontRole::Display, 12) - Px(3)), FontRole::Display, 12,
                pal::kText3, tiles[i].unit);
        }
        RowEnd(o, 72);
        FloatRow(e, c, &C::windInfluence);
        FloatRow(e, c, &C::speedInfluence);
    }
    EndCard();
}

// Live diagram of the arms on the windshield.
void WiperDiagram(const Config& c, const RuntimeStats& s, float h) {
    const ImVec2 o = RowBegin();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (s.wiperArms <= 0 || s.glassWidth <= 0.0 || s.glassHeight <= 0.0) {
        TxtCentered(dl, o + Px(kContentW * 0.5f, h * 0.5f), FontRole::UI, 15, pal::kText3, Tr("braços ainda não medidos", "arms not measured yet"));
        RowEnd(o, h);
        return;
    }
    const float k = std::min(Px(430) / static_cast<float>(s.glassWidth), Px(h - 22) / static_cast<float>(s.glassHeight));
    const float gw = static_cast<float>(s.glassWidth) * k, gh = static_cast<float>(s.glassHeight) * k;
    const ImVec2 g0(o.x + (Px(kContentW) - gw) * 0.5f, o.y + Px(4));
    dl->AddRect(g0, g0 + ImVec2(gw, gh), Cl(pal::kStrong), Px(10), Px(1.5f));
    auto G = [&](double x, double y) { return ImVec2(g0.x + static_cast<float>((x + 0.5 * s.glassWidth) * k), g0.y + gh - static_cast<float>(y * k)); };
    ImU32 blade = pal::kText3;
    if (s.wiperDrive == "game" || s.wiperDrive == "tracked") blade = pal::kAuto;
    else if (c.wiperSource == WiperSource::Manual) blade = pal::kManual;
    else if (s.wiperDrive == "model") blade = pal::kText2;
    dl->PushClipRect(g0, g0 + ImVec2(gw, gh), true); // the sweeps inside the glass outline; pivots and arms drawn after
    for (int a = 0; a < s.wiperArms && a < 4; ++a) {
        dl->PathArcTo(G(s.wiperPivotX[a], s.wiperPivotY[a]), static_cast<float>(s.wiperLength[a]) * k, IM_PI, 2.0f * IM_PI);
        dl->PathStroke(Cl(pal::kWhite, 0.06f), Px(1));
    }
    dl->PopClipRect();
    for (int a = 0; a < s.wiperArms && a < 4; ++a) {
        const ImVec2 pv = G(s.wiperPivotX[a], s.wiperPivotY[a]);
        const float len = static_cast<float>(s.wiperLength[a]) * k;
        const double inner = s.wiperInner[a] > 0.0 ? s.wiperInner[a] : s.wiperLength[a] / 3.0;
        const ImVec2 dir(static_cast<float>(std::cos(s.wiperAngle[a])), -static_cast<float>(std::sin(s.wiperAngle[a])));
        const ImVec2 mid = pv + dir * (static_cast<float>(inner) * k), tip = pv + dir * len;
        dl->AddLine(pv, mid, Cl(pal::kText3), Px(2));
        dl->AddLine(mid, tip, Cl(blade), Px(3));
        dl->AddCircleFilled(pv, Px(3), Cl(pal::kText2));
    }
    RowEnd(o, h);
}

void KeyValue(const char* key, const char* value, ImU32 col = pal::kText) {
    const ImVec2 o = RowBegin();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    Txt(dl, o + Px(0, 2), FontRole::UI, 14, pal::kText2, key);
    TxtFit(dl, o + Px(150, 2), FontRole::UI, 14, col, value, Px(296));
    RowEnd(o, 20);
}

void HotkeyRow(Plugin& p, Plugin::HotkeyTarget which = Plugin::HotkeyTarget::Menu); // (defined below)

void PageWipers(Plugin& p, Edits& e, const Live& L) {
    Config& c = p.MutableConfig();
    const RuntimeStats& s = p.Stats();
    const char* off = Tr("os limpadores estão desligados", "the wipers are off");
    // (the source and the assumed speed are debugging settings - the user, 2026-11-17: "remove o Source e o Speed, aquilo é coisa de
    // debug"; they stay in the file. The blades' residue and wear only)
    if (BeginCard("##card.wipers.source", 0, 0, 170, Tr("LIMPADORES", "WIPERS"), L.wipers.chip, nullptr, L.wipers.tip)) {
        // The residue the blades leave (the smear after each pass): the cabin's damage in the game too, or the player's own value (the
        // user, 2026-11-17: "coloca ela pra seguir o dano da cabine também, ai o Blade residue também ganha opção de game ou manual").
        EnumRow(e, c, FindEnum("Wipers", "ResidueSource"), kOriginColors, c.wiperSource == WiperSource::Off ? off : nullptr);
        RowOpts ro;
        if (c.wiperSource == WiperSource::Off) {
            ro.idle = off;
        } else if (c.residueSource == BladeWearSource::Game) {
            ro.idle = Tr("segue o dano da cabine no jogo", "follows the cabin's damage in the game");
            ro.pill = Num(s.bladeResidue, 2);
        }
        FloatRow(e, c, &C::wiperResidue, ro);
        // The blades' wear: the cabin's damage in the game, or the player's own value (the worn look without a damaged truck).
        EnumRow(e, c, FindEnum("Wipers", "BladeWearSource"), kOriginColors, c.wiperSource == WiperSource::Off ? off : nullptr);
        RowOpts wear;
        if (c.wiperSource == WiperSource::Off) {
            wear.idle = off;
        } else if (c.bladeWearSource == BladeWearSource::Game) {
            wear.idle = Tr("segue o dano da cabine no jogo", "follows the cabin's damage in the game");
            wear.pill = Num(s.cabinWearGame, 2);
        }
        FloatRow(e, c, &C::bladeWear, wear);
    }
    EndCard();

    if (BeginCard("##card.wipers.dirt", 0, 180, 332, Tr("VIDRO SUJO", "DIRTY GLASS"))) {
        BoolRow(e, c, &C::dirtEnabled);
        if (c.dirtEnabled) {
            FloatRow(e, c, &C::dirtAmount);
            EnumRow(e, c, FindEnum("Dirt", "Strength"));
            BoolRow(e, c, &C::dirtInsects);
            BoolRow(e, c, &C::dirtRoad);
            EnumRow(e, c, FindEnum("Dirt", "Nozzle"), kOriginColors, nullptr);
            HotkeyRow(p, Plugin::HotkeyTarget::Washer);
            BoolRow(e, c, &C::washerWipes);
            if (Button2(Tr("Sujar agora", "Dirty it now"), 140)) p.SoilGlass();
        }
    }
    EndCard();

    if (BeginCard("##card.wipers.crack", kCol2, 262, 74, Tr("TRINCA", "CRACK"))) {
        EnumRow(e, c, FindEnum("Dirt", "Crack"));
    }
    EndCard();

    if (BeginCard("##card.wipers.now", kCol2, 0, 252, Tr("AGORA", "NOW"), L.wipers.chip, nullptr, L.wipers.tip)) {
        WiperDiagram(c, s, 150);
        char v[224];
        if (s.gameWiperMode > 0) std::snprintf(v, sizeof(v), "%s", WiperModeName(s.gameWiperMode));
        else if (s.gameWiperMode == 0) std::snprintf(v, sizeof(v), "%s", Tr("desligada", "off"));
        else
            std::snprintf(v, sizeof(v), "%s%s", Tr("não lida", "unreadable"),
                          p.LastTelemetry().wipers ? Tr(" (ligados segundo a telemetria)", " (on according to telemetry)") : "");
        KeyValue(Tr("Alavanca do jogo", "Game stalk"), v);
        KeyValue(Tr("Limpeza feita por", "Cleared by"), WiperWho(s.wiperDrive));
        std::snprintf(v, sizeof(v), "%d, %s", s.wiperArms,
                      s.wiperArmsFromGame ? Tr("ajustados às palhetas do jogo", "fitted to the game's blades")
                                          : (s.wiperArmsMeasured ? Tr("medidos", "measured") : Tr("estimados", "estimated")));
        KeyValue(Tr("Braços", "Arms"), v);
    }
    EndCard();
}

void PageGlass(Plugin& p, Edits& e, const Live&) {
    Config& c = p.MutableConfig();
    const RuntimeStats& s = p.Stats();
    if (BeginCard("##card.glass.calib", 0, 0, 138, Tr("CALIBRAÇÃO", "CALIBRATION"), c.autoCalibrate ? Chip::Auto : Chip::Manual)) {
        BoolRow(e, c, &C::autoCalibrate, Tone::Auto);
        {
            ImGui::PushID("Glass.Measured");
            const ImVec2 o = RowBegin();
            bool hov = false;
            Label(o, Tr("Medição", "Measurement"), false, false, hov);
            TxtFit(ImGui::GetWindowDrawList(), o + Px(196, 8), FontRole::UI, 14, pal::kText2, s.glassInfo.c_str(), Px(250));
            if (ImGui::IsMouseHoveringRect(o, o + Px(kContentW, kRowH)) && ImGui::IsWindowHovered()) hov = true;
            if (hov) Tip(Tr("Medição", "Measurement"), s.glassInfo.c_str(), Tr("Geometria em uso no momento (texto técnico do registro).", "Geometry currently in use (technical log text)."));
            RowEnd(o);
            ImGui::PopID();
        }
        {
            // The game's own field of view, read from its camera and followed (no setting since 2026-11-04: a value typed
            // over the game's moved the water off the glass and the blades).
            ImGui::PushID("Glass.Fov");
            const ImVec2 o = RowBegin();
            bool hov = false;
            Label(o, Tr("Campo de visão", "Field of view"), false, false, hov);
            // The game's seat menu gives the horizontal FOV of a 4:3 picture: 100 there is 83.6 deg vertical (the projection
            // read on 2026-11-04: 83.58), its 75 the 59.84 deg vertical of the RainTest profile.
            char fov[192];
            if (s.gameFovDeg > 1.0) {
                // Radians to degrees after the doubling: 180 / pi (360 / pi showed the menu's 120 as 240, the user's report).
                const double menuDeg = 2.0 * std::atan(std::tan(s.gameFovDeg * 3.14159265358979 / 360.0) * 4.0 / 3.0) * 180.0 / 3.14159265358979;
                std::snprintf(fov, sizeof(fov), Tr("%s° no jogo (%s° vertical)", "%s° in the game (%s° vertical)"), Num(menuDeg, 0), Num(s.gameFovDeg, 1));
            } else {
                std::snprintf(fov, sizeof(fov), "%s", Tr("lendo do jogo...", "reading it from the game..."));
            }
            TxtFit(ImGui::GetWindowDrawList(), o + Px(196, 8), FontRole::UI, 14, pal::kText2, fov, Px(250));
            if (ImGui::IsMouseHoveringRect(o, o + Px(kContentW, kRowH)) && ImGui::IsWindowHovered()) hov = true;
            if (hov)
                Tip(Tr("Campo de visão", "Field of view"), fov,
                    Tr("O campo de visão da câmera do jogo, lido da projeção dele e acompanhado quando você o muda no jogo ou dá zoom; a "
                       "água usa sempre este. O primeiro valor está na medida do menu do jogo (Ajustes do assento: horizontal, numa imagem "
                       "4:3); o segundo é o vertical, o da projeção.",
                       "The field of view of the game's camera, read from its projection and followed when you change it in the game or "
                       "zoom; the water always uses it. The first value is in the game menu's measure (seat adjustment: horizontal, on a "
                       "4:3 picture); the second is the vertical one, the projection's."));
            RowEnd(o);
            ImGui::PopID();
        }
    }
    EndCard();
    if (BeginCard("##card.glass.windows", 0, 148, 108, Tr("JANELAS COM ÁGUA", "WINDOWS WITH WATER"))) {
        TextBlock(Tr("Quais janelas recebem água, o vidro do jogo e as gotas do jogo agora ficam em GRÁFICOS.",
                     "Which windows get water, the game's glass and the game's drops are now under GRAPHICS."),
                  32, pal::kText3, 13.0f);
        ImGui::SetCursorScreenPos(ImGui::GetCursorScreenPos() + Px(0, 2));
        if (Button2(Tr("Abrir GRÁFICOS > JANELAS", "Open GRAPHICS > WINDOWS"), 220)) {
            g_page = kPageGraphics;
            g_gfxTab = kGfxWindows;
        }
    }
    EndCard();
    const bool measured = c.autoCalibrate && s.glassInfo.rfind("default", 0) != 0;
    const Chip gchip = measured ? Chip::Initial : (!c.autoCalibrate ? Chip::InUse : Chip::None);
    if (BeginCard("##card.glass.geometry", kCol2, 0, 234, Tr("GEOMETRIA DO PARA-BRISA", "WINDSHIELD GEOMETRY"), gchip)) {
        RowOpts o;
        if (measured) o.idle = Tr("a calibração automática já mediu este caminhão", "automatic calibration has measured this truck");
        else if (!c.autoCalibrate) o.fill = pal::kManual;
        for (auto m : {&C::glassDistance, &C::glassRake, &C::glassWidth, &C::glassHeight, &C::glassBottom, &C::glassCenterX}) FloatRow(e, c, m, o);
    }
    EndCard();
}

// The hotkey rows: the panel's own and the air conditioning's. Both change by capture (Plugin::BeginHotkeyCapture).
void HotkeyRow(Plugin& p, Plugin::HotkeyTarget which) {
    const Config& c = p.MutableConfig();
    const bool menu = which == Plugin::HotkeyTarget::Menu;
    const bool menu2 = which == Plugin::HotkeyTarget::MenuSecondary;
    const bool washer = which == Plugin::HotkeyTarget::Washer;
    ImGui::PushID(menu ? "General.MenuHotkey" : menu2 ? "General.MenuHotkey2" : washer ? "Dirt.WasherHotkey" : "Climate.AcHotkey");
    const ImVec2 o = RowBegin();
    bool hov = false;
    Label(o,
          menu ? Tr("Atalho do painel", "Panel hotkey")
          : menu2 ? Tr("Atalho secundário", "Second hotkey")
          : washer ? Tr("Tecla do borrifador", "Washer hotkey")
                   : Tr("Atalho do ar", "Air hotkey"),
          false, false, hov);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (p.CapturingTarget() == which) {
        const ImVec2 a = o + Px(196, 4), b = o + Px(446, 28);
        const float pulse = 0.35f + 0.35f * std::sin(4.0f * static_cast<float>(ImGui::GetTime()));
        dl->AddRectFilled(a, b, Cl(pal::kControl), Px(6));
        dl->AddRect(a, b, Cl(pal::kWhite, pulse), Px(6), Thin());
        Txt(dl, a + ImVec2(Px(10), (Px(24) - FontPx(FontRole::UI, 14)) * 0.5f), FontRole::UI, 14, pal::kText,
            Tr("Pressione as teclas… (Esc cancela)", "Press the keys… (Esc cancels)"));
    } else {
        const std::string washerText = washer ? FormatHotkey(c.washerHotkey) : std::string();
        const char* text = menu ? HotkeyText(c) : menu2 ? MenuHotkey2Text(c) : washer ? washerText.c_str() : AcHotkeyText(c);
        float x = o.x + Px(196);
        const char* k = text;
        while (*k) {
            const char* plus = std::strchr(k, '+');
            const char* end = plus ? plus : k + std::strlen(k);
            const float w = std::max(Px(24), TextSize(FontRole::Display, 13, k, end).x + Px(16));
            const ImVec2 a(x, o.y + Px(4)), b(x + w, o.y + Px(28));
            dl->AddRectFilled(a + Px(0, 2), b + Px(0, 2), Cl(pal::kKeyShadow), Px(4));
            dl->AddRectFilled(a, b, Cl(pal::kControl), Px(4));
            dl->AddRect(a, b, Cl(pal::kStrong), Px(4), Thin());
            const ImVec2 ts = TextSize(FontRole::Display, 13, k, end);
            Txt(dl, ImVec2(x + (w - ts.x) * 0.5f, o.y + Px(16) - ts.y * 0.5f), FontRole::Display, 13, pal::kText, k, end);
            x += w;
            if (!plus) break;
            x += Px(4);
            Txt(dl, ImVec2(x, o.y + Px(16) - FontPx(FontRole::UI, 14) * 0.5f), FontRole::UI, 14, pal::kText3, "+");
            x += TextSize(FontRole::UI, 14, "+").x + Px(4);
            k = plus + 1;
        }
        ImGui::SetCursorScreenPos(o + Px(366, 2));
        if (Button2(Tr("Trocar", "Change"), 80)) p.BeginHotkeyCapture(which);
        if (HoverTip()) hov = true;
    }
    if (hov && menu)
        Tip(Tr("Atalho do painel", "Panel hotkey"),
            Tr("Tecla ou combinação que abre e fecha este painel. Clique em Trocar e pressione a nova combinação; Esc cancela.",
               "Key or combination that opens and closes this panel. Click Change and press the new combination; Esc cancels."),
            Tr("Padrão: Alt+R · [General] MenuHotkey", "Default: Alt+R · [General] MenuHotkey"));
    else if (hov && menu2)
        Tip(Tr("Atalho secundário do painel", "Second panel hotkey"),
            Tr("Uma segunda tecla ou combinação que também abre e fecha este painel. Clique em Trocar e pressione a nova combinação; "
               "Esc cancela.",
               "A second key or combination that also opens and closes this panel. Click Change and press the new combination; Esc cancels."),
            Tr("Padrão: Ctrl+Shift+R · [General] MenuHotkey2", "Default: Ctrl+Shift+R · [General] MenuHotkey2"));
    else if (hov && washer)
        Tip(Tr("Tecla do borrifador", "Washer hotkey"),
            Tr("Borrifa água no para-brisa. Ligue o limpador do caminhão para ele limpar.",
               "Squirts water on the windshield. Switch the truck's wipers on to wipe it."),
            Tr("Padrão: Alt+J · [Dirt] WasherHotkey", "Default: Alt+J · [Dirt] WasherHotkey"));
    else if (hov)
        Tip(Tr("Atalho do ar-condicionado", "Air conditioning hotkey"),
            Tr("Tecla ou combinação que liga e desliga o ar-condicionado da cabine. Clique em Trocar e pressione a nova combinação; "
               "Esc cancela. Não pode ser a mesma do painel.",
               "Key or combination that switches the cabin's air conditioning on and off. Click Change and press the new combination; "
               "Esc cancels. It cannot be the panel's."),
            Tr("Padrão: Alt+C · [Climate] AcHotkey", "Default: Alt+C · [Climate] AcHotkey"));
    RowEnd(o);
    ImGui::PopID();
}

// A drop-down of the panel's languages at the cursor, `width` at scale 1 and 28 high like the segmented controls: the field shows
// the language in use and the list opens below it (above when the screen has no room), each language named in its own script,
// the one in use marked. Returns true and sets `chosen` when a language is clicked. The list closes on a click outside it and
// on Esc, like the panel's other popups.
bool LanguageDropdown(const char* id, Lang current, float width, Lang* chosen, bool* hovered = nullptr) {
    ImGui::PushID(id);
    const ImVec2 p0 = ImGui::GetCursorScreenPos(), size = Px(width, 28);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool pressed = ImGui::InvisibleButton("##field", size);
    const bool hv = ImGui::IsItemHovered(), ac = ImGui::IsItemActive();
    if (pressed) ImGui::OpenPopup("##list");
    const bool open = ImGui::IsPopupOpen("##list");
    if (hovered && !open && HoverTip()) *hovered = true;
    dl->AddRectFilled(p0, p0 + size, Cl(ac || open ? pal::kActive : (hv ? pal::kHover : pal::kControl)), Px(6));
    dl->AddRect(p0, p0 + size, Cl(hv || open ? pal::kStrong : pal::kLineCard), Px(6), Thin());
    {
        FontLangScope script(current);
        TxtFit(dl, ImVec2(p0.x + Px(12), p0.y + (size.y - FontPx(FontRole::UI, 15)) * 0.5f - Px(1)), FontRole::UI, 15, pal::kText,
               LangNativeName(current), size.x - Px(12 + 34));
    }
    DrawChevron(dl, ImVec2(p0.x + size.x - Px(18), p0.y + size.y * 0.5f), open, hv || open ? pal::kText : pal::kText2);

    int count = 0;
    for (int i = 0; i < kLangCount; ++i) count += LanguageDrawable(LangAt(i)) ? 1 : 0;
    const float rowH = Px(32), gap = Px(2), listH = static_cast<float>(count) * (rowH + gap) - gap + Px(20);
    const bool above = ImGui::GetIO().DisplaySize.y - (p0.y + size.y) - Px(8) < listH;
    ImGui::SetNextWindowPos(above ? ImVec2(p0.x, p0.y - Px(4)) : ImVec2(p0.x, p0.y + size.y + Px(4)), ImGuiCond_Always,
                            ImVec2(0.0f, above ? 1.0f : 0.0f));
    // (ten languages since 2026-11-16: on a short picture or at a large scale the list scrolls within the room it has)
    const float room = above ? p0.y - Px(12) : ImGui::GetIO().DisplaySize.y - (p0.y + size.y) - Px(12);
    ImGui::SetNextWindowSizeConstraints(ImVec2(size.x, 0.0f), ImVec2(size.x, std::max(Px(120), room)));
    bool picked = false;
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(pal::kPopup)); // opaque: the tabs must not show through
    if (BeginMenuPopup("##list")) {
        ImDrawList* pdl = ImGui::GetWindowDrawList();
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, gap));
        for (int i = 0; i < kLangCount; ++i) {
            const Lang l = LangAt(i);
            if (!LanguageDrawable(l)) continue;
            ImGui::PushID(i);
            const ImVec2 a = ImGui::GetCursorScreenPos(), isz(size.x - Px(24), rowH);
            const bool clicked = ImGui::InvisibleButton("##item", isz);
            const bool ihv = ImGui::IsItemHovered(), iac = ImGui::IsItemActive();
            const bool on = l == current;
            if (iac) pdl->AddRectFilled(a, a + isz, Cl(pal::kActive), Px(4));
            else if (ihv || on) pdl->AddRectFilled(a, a + isz, Cl(ihv ? pal::kHover : pal::kControl), Px(4));
            {
                FontLangScope script(l);
                TxtFit(pdl, ImVec2(a.x + Px(10), a.y + (rowH - FontPx(FontRole::UI, 15)) * 0.5f - Px(1)), FontRole::UI, 15,
                       on || ihv ? pal::kText : pal::kText2, LangNativeName(l), isz.x - Px(10 + 32));
            }
            if (on) DrawCheck(pdl, ImVec2(a.x + isz.x - Px(16), a.y + rowH * 0.5f), pal::kFill);
            if (clicked) {
                *chosen = l;
                picked = true;
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopID();
        }
        ImGui::PopStyleVar();
        EndMenuPopup();
    }
    ImGui::PopStyleColor();
    ImGui::PopID();
    return picked;
}

// The panel's language: a drop-down; the change applies from the next frame.
void LanguageRow(Edits& e, Config& c) {
    ImGui::PushID("General.Language");
    const ImVec2 o = RowBegin();
    bool hov = false;
    Label(o, Tr("Idioma", "Language"), false, false, hov);
    ImGui::SetCursorScreenPos(o + Px(196, 2));
    const Lang now = CurrentLang();
    Lang picked = now;
    if (LanguageDropdown("##lang", now, 250, &picked, &hov) && picked != now) {
        c.language = LangSetting(picked);
        e.save = true;
    }
    if (hov) Tip(Tr("Idioma", "Language"), Tr("Idioma dos textos e números do painel.", "Language of the panel's texts and numbers."), "[General] Language");
    RowEnd(o);
    ImGui::PopID();
}

// The air conditioning's switch: a row like the settings' own, but it acts on the cabin now (Plugin::SetAirConditioning) and is
// not saved; AcStartsOn is what carries over to the next session.
void AirConditioningRow(Plugin& p) {
    ImGui::PushID("Climate.Ac");
    const ImVec2 o = RowBegin();
    bool hov = false;
    bool on = p.AirConditioning();
    Label(o, Tr("Ar-condicionado", "Air conditioning"), false, false, hov);
    ImGui::SetCursorScreenPos(o + Px(196, 6));
    bool toggled = Switch("##v", &on, Tone::Neutral, false, &hov);
    SwitchState(ImGui::GetWindowDrawList(), o + Px(242, 16) - ImVec2(0, FontPx(FontRole::Display, 11) * 0.5f), on);
    if (toggled) p.SetAirConditioning(on, "panel");
    if (hov)
        Tip(Tr("Ar-condicionado", "Air conditioning"),
            Tr("O jogo não tem ar-condicionado: este é o do mod. Desligado, o vidro embaça por dentro na chuva; ligado, o ar das saídas "
               "desembaça o vidro e faz um leve som de ventilação. Vale só para esta sessão; para começar ligado, use Ar ligado ao iniciar.",
               "The game has no air conditioning: this is the mod's own. Off, the glass fogs up on the inside in rain; on, the air from the "
               "vents clears it and makes a light blower sound. It lasts for this session; to start on, use Air on at start."),
            Tr("Atalho configurável abaixo · não é salvo", "Hotkey set below · not saved"));
    RowEnd(o);
    ImGui::PopID();
}

void PageClimate(Plugin& p, Edits& e, const Live&) {
    Config& c = p.MutableConfig();
    const bool on = p.AirConditioning();
    // Off (the default): the one switch that enables it, and nothing of the air conditioning - it does not exist then.
    const char* readout = !c.interiorFog ? Tr("desligado", "off") : (on ? Tr("A/C: ligado", "A/C: on") : Tr("A/C: desligado", "A/C: off"));
    if (BeginCard("##card.climate.fog", 0, 0, c.interiorFog ? 170.0f : 122.0f, Tr("EMBAÇADO", "FOG"), Chip::None, readout)) {
        BoolRow(e, c, &C::interiorFog);
        if (c.interiorFog) {
            AirConditioningRow(p);
            FloatRow(e, c, &C::fogStrength);
            FloatRow(e, c, &C::fogSpeed);
        } else {
            TextBlock(Tr("Desligado, o vidro não embaça por dentro e o ar-condicionado do mod não existe: nem atalho, nem som. Ligue para "
                         "o vidro embaçar na chuva e o ar-condicionado desembaçar.",
                         "Off, the glass never fogs up inside and the mod's air conditioning does not exist: no hotkey, no sound. Switch it "
                         "on for the glass to fog up in rain and the air conditioning to clear it."),
                      64);
        }
    }
    EndCard();
    if (!c.interiorFog) return;
    if (BeginCard("##card.climate.air", kCol2, 0, 234, Tr("AR E ATALHO", "AIR AND HOTKEY"))) { // (one row more since AcIntensity, 2026-11-17)
        HotkeyRow(p, Plugin::HotkeyTarget::AirConditioning);
        BoolRow(e, c, &C::acStartsOn);
        FloatRow(e, c, &C::acIntensity);
        FloatRow(e, c, &C::acVolume);
        BoolRow(e, c, &C::fogHint);
        TextBlock(Tr("Na chuva, com o ar desligado, o vidro embaça por dentro aos poucos; com o ar ligado, o vidro vai desembaçando.",
                     "In rain with the air off, the inside of the glass fogs up gradually; with the air on, the glass clears."),
                  64);
    }
    EndCard();
}

void PageSystem(Plugin& p, Edits& e, const Live&) {
    Config& c = p.MutableConfig();
    static char s_cfgPath[512] = "";
    static const char* s_cfgName = s_cfgPath;
    if (!s_cfgPath[0]) {
        std::snprintf(s_cfgPath, sizeof(s_cfgPath), "%s", p.ConfigPath().string().c_str());
        const char* slash = std::strrchr(s_cfgPath, '\\');
        s_cfgName = slash ? slash + 1 : s_cfgPath;
    }
    if (BeginCard("##card.system.mod", 0, 0, 266, "MOD")) { // (one row more since the second panel hotkey, 2026-11-16)
        BoolRow(e, c, &C::enabled);
        LanguageRow(e, c);
        HotkeyRow(p);
        HotkeyRow(p, Plugin::HotkeyTarget::MenuSecondary);
        {
            ImGui::PushID("System.File");
            const ImVec2 o = RowBegin();
            bool hov = false;
            Label(o, Tr("Arquivo", "File"), false, false, hov);
            TxtFit(ImGui::GetWindowDrawList(), o + Px(196, 8), FontRole::UI, 14, pal::kText2, s_cfgName, Px(250));
            if (ImGui::IsMouseHoveringRect(o, o + Px(kContentW, kRowH)) && ImGui::IsWindowHovered()) hov = true;
            if (hov)
                Tip(Tr("Arquivo de configuração", "Configuration file"), s_cfgPath,
                    Tr("Cada alteração no painel é salva imediatamente neste arquivo.", "Every change in the panel is saved to this file immediately."));
            RowEnd(o);
            ImGui::PopID();
        }
        {
            ImGui::PushID("System.Buttons");
            const ImVec2 o = RowBegin();
            bool hov = false;
            Label(o, Tr("Configuração", "Configuration"), false, false, hov);
            ImGui::SetCursorScreenPos(o + Px(196, 2));
            if (Button2(Tr("Salvar agora", "Save now"), 120)) e.save = true;
            ImGui::SetCursorScreenPos(o + Px(326, 2));
            if (Button2(Tr("Recarregar", "Reload"), 120)) {
                p.ReloadConfig();
                g_reloadedAt = ImGui::GetTime();
            }
            if (HoverTip())
                Tip(Tr("Recarregar", "Reload"),
                    Tr("Lê novamente o arquivo de configuração, descartando alterações ainda não salvas.",
                       "Reads the configuration file again, discarding changes not yet saved."));
            RowEnd(o);
            ImGui::PopID();
        }
        BoolRow(e, c, &C::hotReload);
    }
    EndCard();

    if (BeginCard("##card.system.log", kCol2, 0, 74, Tr("REGISTRO", "LOGGING"))) {
        ImGui::PushID("General.LogLevel");
        const ImVec2 o = RowBegin();
        bool hov = false;
        static const char* const kValues[] = {"ERROR", "WARN", "INFO", "DEBUG", "TRACE"};
        const char* labels[] = {Tr("ERRO", "ERROR"), Tr("AVISO", "WARNING"), "INFO", Tr("DEPURAÇÃO", "DEBUG"), Tr("DETALHADO", "TRACE")};
        int sel = 2;
        for (int i = 0; i < 5; ++i)
            if (IEquals(c.logLevel, kValues[i])) sel = i;
        Label(o, Tr("Nível", "Level"), false, !IEquals(c.logLevel, Defaults().logLevel), hov, 92.0f);
        ImGui::SetCursorScreenPos(o + Px(100, 2));
        const int k = Seg(labels, 5, sel, 346, nullptr, false, &hov);
        if (k >= 0 && k != sel) {
            c.logLevel = kValues[k];
            e.save = true;
        }
        if (hov)
            Tip(Tr("Nível de registro", "Log level"),
                Tr("Quantidade de informação gravada em RealisticRainPlugin.log. INFO é suficiente para relatar problemas; DEPURAÇÃO "
                   "e DETALHADO são indicados para testes.",
                   "Amount of information written to RealisticRainPlugin.log. INFO is enough to report issues; DEBUG and TRACE are "
                   "meant for testing."),
                Tr("Padrão: INFO · [General] LogLevel", "Default: INFO · [General] LogLevel"));
        RowEnd(o);
        ImGui::PopID();
    }
    EndCard();
}

void ChipToggle(Edits& e, const char* id, bool* v, ImVec2 pos, const char* text, bool idle, bool* hovered) {
    ImGui::SetCursorScreenPos(pos);
    if (ImGui::InvisibleButton(id, Px(72, 24))) {
        *v = !*v;
        e.save = true;
    }
    if (hovered && HoverTip()) *hovered = true;
    const bool hv = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 b = pos + Px(72, 24);
    const float a = idle ? 0.6f : 1.0f;
    if (*v) dl->AddRectFilled(pos, b, Cl(hv ? pal::kWhite : pal::kFill, a), Px(6));
    else {
        dl->AddRectFilled(pos, b, Cl(hv ? pal::kHover : pal::kControl, a), Px(6));
        dl->AddRect(pos, b, Cl(pal::kLineCard, a), Px(6), Thin());
    }
    TxtCentered(dl, pos + Px(36, 12), FontRole::Display, 12, *v ? pal::kOnLight : pal::kText2, text);
}

void PageDiagnostics(Plugin& p, Edits& e, const Live&) {
    Config& c = p.MutableConfig();
    const RuntimeStats& s = p.Stats();
    const auto& t = p.LastTelemetry();
    const char* needDebug = c.debugMode ? nullptr : Tr("o modo de depuração está desligado", "debug mode is off");
    char lead[400] = "";
    if (needDebug) NoEffectLead(lead, sizeof(lead), needDebug);
    if (BeginCard("##card.diag.tools", 0, 0, 266, Tr("FERRAMENTAS", "TOOLS"))) {
        BoolRow(e, c, &C::debugMode);
        {
            ImGui::PushID("Debug.Show");
            const ImVec2 o = RowBegin();
            bool hov = false;
            Label(o, Tr("Exibir", "Show"), needDebug != nullptr, c.showStats != Defaults().showStats || c.showVectors != Defaults().showVectors, hov);
            ChipToggle(e, "##hud", &c.showStats, o + Px(196, 4), "HUD", needDebug != nullptr, &hov);
            ChipToggle(e, "##vec", &c.showVectors, o + Px(276, 4), Tr("VETORES", "VECTORS"), needDebug != nullptr, &hov);
            if (hov)
                Tip(Tr("Exibir", "Show"),
                    Tr("HUD: janela compacta com FPS, custo e estado, visível com o painel fechado. Vetores: forças que movem a água "
                       "(gravidade, inércia, ar e vento) e o ângulo da chuva.",
                       "HUD: compact window with FPS, cost and status, shown while the panel is closed. Vectors: forces that move the "
                       "water (gravity, inertia, air and wind) and the rain angle."),
                    "[Debug] ShowStats · [Debug] ShowVectors", nullptr, lead);
            RowEnd(o);
            ImGui::PopID();
        }
        {
            const EnumField* f = FindEnum("Debug", "View");
            ImGui::PushID("Debug.View");
            const ImVec2 o = RowBegin();
            bool hov = false;
            Label(o, LabelOf(*f), needDebug != nullptr, IsChanged(c, *f), hov);
            ImGui::SetCursorScreenPos(o + Px(196, 2));
            ImGui::SetNextItemWidth(Px(250));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(Px(10), (Px(28) - ImGui::GetFontSize()) * 0.5f));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, Thin());
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, Px(8, 2));
            ImGui::PushStyleColor(ImGuiCol_Border, pal::kLineCard);
            const int sel = EnumIndex(c, *f);
            if (ImGui::BeginCombo("##v", OptionOf(*f, sel), ImGuiComboFlags_HeightLarge)) {
                for (int i = 0; i < f->count; ++i) {
                    if (ImGui::Selectable(OptionOf(*f, i), i == sel)) {
                        f->set(c, f->values[i]);
                        e.save = true;
                    }
                }
                ImGui::EndCombo();
            }
            if (HoverTip()) hov = true;
            ImGui::PopStyleColor();
            ImGui::PopStyleVar(3);
            if (hov) Tip(LabelOf(*f), TipOf(*f), Tr("Padrão: Nenhuma · [Debug] View", "Default: None · [Debug] View"), nullptr, lead);
            RowEnd(o);
            ImGui::PopID();
        }
        {
            ImGui::PushID("Debug.Seed");
            const BoolField* f = FindField(&C::fixedSeed);
            const ImVec2 o = RowBegin();
            bool hov = false;
            if (Label(o, LabelOf(*f), false, c.fixedSeed != Defaults().fixedSeed || c.debugSeed != Defaults().debugSeed, hov)) {
                c.fixedSeed = !c.fixedSeed;
                e.save = true;
            }
            ImGui::SetCursorScreenPos(o + Px(196, 6));
            if (Switch("##v", &c.fixedSeed, Tone::Neutral, false, &hov)) e.save = true;
            ImGui::SetCursorScreenPos(o + Px(336, 2));
            {
                FontScope font(FontRole::Num, 15);
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(Px(8), (Px(28) - ImGui::GetFontSize()) * 0.5f));
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, Thin());
                ImGui::PushStyleColor(ImGuiCol_Border, pal::kLineCard);
                ImGui::SetNextItemWidth(Px(110));
                if (!c.fixedSeed) ImGui::BeginDisabled();
                ImGui::InputScalar("##n", ImGuiDataType_U32, &c.debugSeed, nullptr, nullptr, "%u");
                if (HoverTip()) hov = true;
                if (ImGui::IsItemDeactivatedAfterEdit()) e.save = true;
                if (!c.fixedSeed) ImGui::EndDisabled();
                ImGui::PopStyleColor();
                ImGui::PopStyleVar(2);
            }
            if (hov) Tip(LabelOf(*f), TipOf(*f), Tr("Padrão: desligado, 1337 · [Debug] FixedSeed, DebugSeed", "Default: off, 1337 · [Debug] FixedSeed, DebugSeed"));
            RowEnd(o);
            ImGui::PopID();
        }
        BoolRow(e, c, &C::testHarness);
        BoolRow(e, c, &C::frameDiagnostics);
        {
            ImGui::PushID("Debug.Capture");
            const ImVec2 o = RowBegin();
            bool hov = false;
            Label(o, Tr("Testes", "Tests"), false, false, hov);
            ImGui::SetCursorScreenPos(o + Px(196, 2));
            const bool capturing = p.Tracker().Capturing();
            if (capturing) ImGui::BeginDisabled();
            if (Button2(capturing ? Tr("Capturando…", "Capturing…") : Tr("Quadro", "Frame"), 80)) p.RequestFrameCapture(2);
            if (capturing) ImGui::EndDisabled();
            bool frameHov = HoverTip();
            // The developer DLL's window (RealisticRainDev.dll, developer machines only): its button, when it is attached.
            const RRDevExtension* dev = DevExtension();
            bool devHov = false;
            if (dev && dev->drawWindow && dev->windowButtonPt && dev->windowButtonEn) {
                ImGui::SetCursorScreenPos(o + Px(284, 2));
                if (Button2(Tr(dev->windowButtonPt, dev->windowButtonEn), 162)) g_devWindow = !g_devWindow;
                devHov = HoverTip();
            }
            if (frameHov || (hov && !devHov))
                Tip(Tr("Estrutura do quadro", "Frame structure"),
                    Tr("Grava RealisticRainPlugin.frames.txt ao lado da DLL, com os render targets, os buffers de profundidade e as "
                       "chamadas de desenho de dois quadros.",
                       "Writes RealisticRainPlugin.frames.txt next to the DLL, listing the render targets, depth buffers and draw calls "
                       "of two frames."));
            else if (devHov)
                Tip(Tr(dev->windowButtonPt, dev->windowButtonEn),
                    Tr("Ferramentas do desenvolvedor (RealisticRainDev.dll): abre a janela delas ao lado do painel.",
                       "Developer tools (RealisticRainDev.dll): opens their window next to the panel."));
            RowEnd(o);
            ImGui::PopID();
        }
    }
    EndCard();

    // Measurements: refreshed 4 times a second into a fixed buffer.
    static char s_meas[6144] = "";
    static double s_measAt = -1.0;
    static Lang s_measLang = Lang::PtBR;
    const double now = ImGui::GetTime();
    if (now - s_measAt >= 0.25 || s_measAt < 0.0 || s_measLang != CurrentLang()) {
        s_measAt = now;
        s_measLang = CurrentLang();
        static const char* const kCameras[] = {"debug", "behind", "interior", "bumper", "window", "cabin", "wheel", "top", "top_fixed", "tv", "side", "cinematic", "wander", "custom"};
        const char* cam = s.gameCamera >= 0 && s.gameCamera < static_cast<int>(std::size(kCameras)) ? kCameras[s.gameCamera] : "?";
        std::snprintf(
            s_meas, sizeof(s_meas),
            Tr("FPS %s (%s ms) · CPU do mod %s ms\n"
               "GPU: simulação %s · composição %s · total %s ms\n"
               "Gotas %u de %u · água %s mL · impactos %s/s\n"
               "Chuva %s (%s mm/h) · fonte %s · cobertura %s (%s)\n"
               "Vento médio %s m/s (base %s + chuva %s)\n"
               "Limpadores: %s\nLimpeza: %s · braços %d%s\nPalhetas do jogo: %s\n"
               "Câmera em relação ao vidro do jogo: parado %s mm, em movimento %s mm (máx. %s mm)\n"
               "Back buffer %ux%u %s · injeção %s\nProfundidade: %s\nPara-brisa: %s\nQuadro: %u passes, %u draws\n"
               "Câmera: %s (%d, fonte %s)\nMemória do jogo: %s\n"
               "Caminhão: %s · telemetria %s, %llu quadros, hora no jogo %02u:%02u\n%s%s",
               "FPS %s (%s ms) · mod CPU %s ms\n"
               "GPU: simulation %s · compositing %s · total %s ms\n"
               "Drops %u of %u · water %s mL · impacts %s/s\n"
               "Rain %s (%s mm/h) · source %s · cover %s (%s)\n"
               "Mean wind %s m/s (base %s + rain %s)\n"
               "Wipers: %s\nCleared by: %s · arms %d%s\nGame blades: %s\n"
               "Camera against the game's glass: still %s mm, moving %s mm (max %s mm)\n"
               "Back buffer %ux%u %s · injection %s\nDepth: %s\nWindshield: %s\nFrame: %u passes, %u draws\n"
               "Camera: %s (%d, source %s)\nGame memory: %s\n"
               "Truck: %s · telemetry %s, %llu frames, game time %02u:%02u\n%s%s"),
            FpsText(s, 1), Num(s.frameMs, 2), Num(s.cpuPluginMs, 3), Num(s.gpuSimMs, 3), Num(s.gpuCompositeMs, 3), Num(s.gpuTotalMs, 3), s.activeDrops,
            s.dropCapacity, Num(s.waterVolumeMl, 2), Num(s.impactsPerSecond, 0), Num(s.rainIntensity, 2), Num(s.rainRateMmH, 1), s.rainSource.c_str(),
            Num(s.coverFactor, 2), s.coverSource.c_str(), Num(s.windBase, 1), Num(p.ActiveConfig().windSpeed, 1), Num(s.windFromRain, 1), s.wiperState.c_str(),
            s.wiperDrive.c_str(), s.wiperArms, s.wiperArmsFromGame ? Tr(" (do jogo)", " (from the game)") : "", s.gameBlades.c_str(),
            Num(s.cameraGapRest.meanMm, 1), Num(s.cameraGapMoving.meanMm, 1), Num(s.cameraGapMoving.maxMm, 1), s.backBufferWidth, s.backBufferHeight,
            s.backBufferFormat.c_str(), s.injection.c_str(), s.depthInfo.c_str(), s.glassInfo.c_str(), p.Tracker().LastFramePassCount(),
            p.Tracker().LastFrameDraws(), cam, s.gameCamera, s.cameraSource.c_str(), s.memoryReport.c_str(), t.truckId,
            t.paused ? Tr("pausada", "paused") : Tr("ativa", "running"), static_cast<unsigned long long>(t.telemetryFrames), (t.gameTimeMinutes % 1440u) / 60u,
            t.gameTimeMinutes % 60u, s.lastError.empty() ? "" : Tr("Último erro: ", "Last error: "), s.lastError.c_str());
    }
    if (BeginCard("##card.diag.measures", kCol2, 0, 288, Tr("MEDIÇÕES", "MEASUREMENTS"), Chip::None, nullptr, nullptr, true)) {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, Px(0, 2));
        ImGui::PushStyleColor(ImGuiCol_Text, pal::kText2);
        FontScope font(FontRole::UI, 14);
        ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + Px(kContentW - 8));
        {
            // The diagnostic pack and the self-check (Plugin::MakeDiagnosticPack, Plugin::SelfChecks), the check refreshed 4 times a second.
            static std::vector<Plugin::SelfCheck> s_checks;
            static double s_checksAt = -1.0;
            if (now - s_checksAt >= 0.25 || s_checksAt < 0.0) {
                s_checksAt = now;
                s_checks = p.SelfChecks();
            }
            if (Button2(Tr("Gerar pacote de diagnóstico", "Make a diagnostic pack"), 236)) p.MakeDiagnosticPack();
            if (HoverTip())
                Tip(Tr("Pacote de diagnóstico", "Diagnostic pack"),
                    Tr("Grava um .zip em RealisticRainDiagnostics, ao lado da DLL, com o log, as configurações, o autodiagnóstico, os últimos "
                       "20 s quadro a quadro e as gravações automáticas desta sessão. Sem imagens; a pasta do usuário do Windows sai como "
                       "%USERPROFILE%. Mande esse arquivo junto com o relato do problema.",
                       "Writes a .zip to RealisticRainDiagnostics, next to the DLL, with the log, the settings, the self-check, the last 20 s "
                       "frame by frame and this session's automatic recordings. No pictures; the Windows user folder is written as "
                       "%USERPROFILE%. Send that file with the problem's report."));
            if (!p.LastPackPath().empty()) {
                const std::string where = std::string(Tr("Último pacote: ", "Last pack: ")) + Log::Sanitize(p.LastPackPath());
                ImGui::TextUnformatted(where.c_str());
            }
            ImDrawList* dl = ImGui::GetWindowDrawList();
            for (const Plugin::SelfCheck& chk : s_checks) {
                const ImVec2 at = ImGui::GetCursorScreenPos();
                const ImU32 col = chk.level == 0 ? pal::kOk : (chk.level == 1 ? pal::kManual : (chk.level == 2 ? pal::kFault : pal::kText3));
                dl->AddCircleFilled(ImVec2(at.x + Px(5), at.y + FontPx(FontRole::UI, 14) * 0.55f), Px(3.5f), Cl(col));
                ImGui::SetCursorScreenPos(ImVec2(at.x + Px(14), at.y));
                const std::string line = std::string(Tr(chk.namePt.c_str(), chk.nameEn.c_str())) + ": " + Tr(chk.detailPt.c_str(), chk.detailEn.c_str());
                ImGui::TextUnformatted(line.c_str());
            }
            ImGui::Dummy(Px(1, 6));
        }
        ImGui::TextUnformatted(s_meas);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar();
    }
    EndCard();
}

// ---- SCHEDULE page: the rain schedule (src/simulation/rain_schedule.h; plan the design notes, section 7) ----
// The player's schedule (Plugin::MutableSchedule), saved at the end of each edit (Plugin::SaveSchedule). Mouse only, like the rest
// of the panel: no text input (the keyboard stays the game's), so a rain is named by its kind and days and its times are dragged.
int g_schedSel = 0;        // the rain in the editor

const char* SchedDayShort(int d) {
    switch (((d % 7) + 7) % 7) {
    case 0: return Tr("seg", "Mon");
    case 1: return Tr("ter", "Tue");
    case 2: return Tr("qua", "Wed");
    case 3: return Tr("qui", "Thu");
    case 4: return Tr("sex", "Fri");
    case 5: return Tr("sáb", "Sat");
    default: return Tr("dom", "Sun");
    }
}

const char* SchedKindName(sim::RainKind k) {
    switch (k) {
    case sim::RainKind::Drizzle: return Tr("Garoa", "Drizzle");
    case sim::RainKind::Steady: return Tr("Contínua", "Steady rain");
    case sim::RainKind::Shower: return Tr("Pancada", "Shower");
    case sim::RainKind::Storm: return Tr("Tempestade", "Storm");
    }
    return "";
}

void SchedDaysText(char* out, size_t n, std::uint8_t days) {
    days &= sim::kAllDays;
    const char* word = days == sim::kAllDays ? Tr("todos os dias", "every day")
                       : days == sim::kWeekdays ? Tr("dias úteis", "weekdays")
                       : days == sim::kWeekend  ? Tr("fim de semana", "weekend")
                       : days == 0              ? Tr("nenhum dia", "no day")
                                                : nullptr;
    if (word) {
        std::snprintf(out, n, "%s", word);
        return;
    }
    size_t len = 0;
    out[0] = '\0';
    for (int d = 0; d < 7 && len + 1 < n; ++d)
        if (days & (1u << d)) len += static_cast<size_t>(std::snprintf(out + len, n - len, "%s%s", len ? " " : "", SchedDayShort(d)));
}

void SchedHhMm(char* out, size_t n, double minuteOfDay) {
    const int m = ((static_cast<int>(std::floor(minuteOfDay)) % sim::kDayMinutes) + sim::kDayMinutes) % sim::kDayMinutes;
    std::snprintf(out, n, "%02d:%02d", m / 60, m % 60);
}

// A slider row for a value that is not a setting of the .cfg: FloatRow's look, without typing. `done`: an edit ended (save).
void SchedSlider(const char* id, const char* label, const char* tip, float* v, float lo, float hi, float step, const char* pill, bool* done) {
    ImGui::PushID(id);
    const ImVec2 o = RowBegin();
    bool hov = false;
    Label(o, label, false, false, hov);
    ImGui::SetCursorScreenPos(o + Px(196, 4));
    static const ImGuiCol kHidden[] = {ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_SliderGrab, ImGuiCol_SliderGrabActive, ImGuiCol_Text};
    for (ImGuiCol col : kHidden) ImGui::PushStyleColor(col, ImVec4(0, 0, 0, 0));
    {
        FontScope font(FontRole::Num, 15);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(Px(8), (Px(24) - ImGui::GetFontSize()) * 0.5f));
        ImGui::SetNextItemWidth(Px(170));
        ImGui::SliderFloat("##v", v, lo, hi, "%.3f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput);
        ImGui::PopStyleVar();
    }
    ImGui::PopStyleColor(static_cast<int>(std::size(kHidden)));
    const bool sHov = ImGui::IsItemHovered(), sAct = ImGui::IsItemActive();
    if (HoverTip()) hov = true;
    if (ImGui::IsItemDeactivatedAfterEdit()) *done = true;
    if (step > 0.0f) *v = std::clamp(std::round(*v / step) * step, lo, hi);
    ImGuiIO& io = ImGui::GetIO();
    if (sHov && io.MouseWheel != 0.0f) {
        ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
        *v = std::clamp(*v + (io.MouseWheel > 0.0f ? step : -step), lo, hi);
        *done = true;
    }
    const ImRect bb(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float g = ImGui::GetStyle().GrabMinSize, pad = 2.0f;
    const float x0 = bb.Min.x + pad + g * 0.5f, x1 = bb.Max.x - pad - g * 0.5f, yc = std::floor((bb.Min.y + bb.Max.y) * 0.5f);
    const float xg = x0 + (std::clamp(*v, lo, hi) - lo) / (hi - lo) * (x1 - x0);
    dl->AddRectFilled(ImVec2(x0, yc - Px(2)), ImVec2(x1, yc + Px(2)), Cl(pal::kTrack), Px(2));
    dl->AddRectFilled(ImVec2(x0, yc - Px(2)), ImVec2(xg, yc + Px(2)), Cl(pal::kFill), Px(2));
    if (sAct) dl->AddCircleFilled(ImVec2(xg, yc), Px(14), Cl(pal::kWhite, 0.18f));
    else if (sHov) dl->AddCircleFilled(ImVec2(xg, yc), Px(12), Cl(pal::kWhite, 0.10f));
    const float r = (sHov || sAct) ? Px(8) : Px(7);
    dl->AddCircleFilled(ImVec2(xg, yc), r, Cl(pal::kFill));
    dl->AddCircle(ImVec2(xg, yc), r + Px(1), Cl(pal::kCard), 0, Px(2));
    const ImVec2 pmin = o + Px(374, 4), pmax = pmin + Px(72, 24);
    dl->AddRectFilled(pmin, pmax, Cl(pal::kControl), Px(6));
    dl->AddRect(pmin, pmax, (sHov || sAct) ? Cl(pal::kWhite, 0.40f) : Cl(pal::kLineCard), Px(6), Thin());
    TxtRight(dl, ImVec2(pmax.x - Px(8), pmin.y + (Px(24) - FontPx(FontRole::Num, 15)) * 0.5f), FontRole::Num, 15, pal::kText, pill);
    if (hov) Tip(label, tip, Tr("Arraste, ou use a roda do mouse sobre a barra.", "Drag, or use the mouse wheel over the bar."));
    RowEnd(o);
    ImGui::PopID();
}

// The rain's hours on a 24 h bar: two handles dragged in steps of 15 minutes (the mouse wheel over one: 5 minutes); an end before
// the start ends the next day. Under it, what that lasts in real minutes on the game's clock.
void SchedTimeRow(sim::RainSlot& s, bool gameClock, bool* done) {
    ImGui::PushID("time");
    const ImVec2 o = RowBegin();
    bool hov = false;
    Label(o, Tr("Horário", "Time"), false, false, hov, 92.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float x0 = o.x + Px(102), x1 = o.x + Px(330), yc = o.y + Px(16);
    auto X = [&](double minute) { return x0 + (x1 - x0) * static_cast<float>(minute / sim::kDayMinutes); };
    dl->AddRectFilled(ImVec2(x0, yc - Px(3)), ImVec2(x1, yc + Px(3)), Cl(pal::kTrack), Px(3));
    for (int h = 6; h < 24; h += 6) dl->AddLine(ImVec2(X(h * 60.0), yc - Px(6)), ImVec2(X(h * 60.0), yc + Px(6)), Cl(pal::kStrong), Thin());
    const int start = s.start, end = s.end;
    if (end > start) {
        dl->AddRectFilled(ImVec2(X(start), yc - Px(3)), ImVec2(X(end), yc + Px(3)), Cl(pal::kAuto), Px(3));
    } else { // past midnight
        dl->AddRectFilled(ImVec2(X(start), yc - Px(3)), ImVec2(x1, yc + Px(3)), Cl(pal::kAuto), Px(3));
        dl->AddRectFilled(ImVec2(x0, yc - Px(3)), ImVec2(X(end == start ? sim::kDayMinutes : end), yc + Px(3)), Cl(pal::kAuto), Px(3));
    }
    ImGuiIO& io = ImGui::GetIO();
    for (int h = 0; h < 2; ++h) {
        int& m = h == 0 ? s.start : s.end;
        const float hx = X(m);
        ImGui::SetCursorScreenPos(ImVec2(hx - Px(8), yc - Px(11)));
        ImGui::InvisibleButton(h == 0 ? "##start" : "##end", Px(16, 22));
        const bool active = ImGui::IsItemActive(), hovered = ImGui::IsItemHovered();
        if (HoverTip()) hov = true;
        if (active) {
            const float t = std::clamp((io.MousePos.x - x0) / (x1 - x0), 0.0f, 1.0f);
            m = (static_cast<int>(std::lround(t * sim::kDayMinutes / 15.0f)) * 15) % sim::kDayMinutes;
        }
        if (ImGui::IsItemDeactivated()) *done = true;
        if (hovered && io.MouseWheel != 0.0f) {
            ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
            m = ((m + (io.MouseWheel > 0.0f ? 5 : -5)) % sim::kDayMinutes + sim::kDayMinutes) % sim::kDayMinutes;
            *done = true;
        }
        dl->AddCircleFilled(ImVec2(X(m), yc), (active || hovered) ? Px(8) : Px(7), Cl(pal::kFill));
        dl->AddCircle(ImVec2(X(m), yc), ((active || hovered) ? Px(8) : Px(7)) + Px(1), Cl(pal::kCard), 0, Px(2));
    }
    char a[8], b[8], text[40];
    SchedHhMm(a, sizeof(a), s.start);
    SchedHhMm(b, sizeof(b), s.end);
    std::snprintf(text, sizeof(text), "%s \xE2\x80\x93 %s", a, b);
    TxtRight(dl, ImVec2(o.x + Px(kContentW), o.y + (Px(kRowH) - FontPx(FontRole::Num, 15)) * 0.5f), FontRole::Num, 15, pal::kText, text);
    if (hov)
        Tip(Tr("Horário", "Time"),
            Tr("Arraste as pontas da faixa (passos de 15 minutos); a roda do mouse sobre uma ponta anda 5 minutos. Um fim antes do início "
               "termina no dia seguinte: a chuva pertence ao dia em que começa.",
               "Drag the ends of the bar (15 minute steps); the mouse wheel over an end moves it 5 minutes. An end before the start ends the "
               "next day: the rain belongs to the day it starts on."));
    RowEnd(o);
    ImGui::PopID();
}

// What a rain lasts in real time (the editor card's readout): on the game's clock a game hour is ~3 real minutes on the road
// (local.scale ~19-20) and 20 standing still or in a town.
void SchedLengthText(char* out, size_t n, const sim::RainSlot& s, bool gameClock) {
    const double length = s.DurationMinutes();
    if (gameClock)
        std::snprintf(out, n, Tr("%s h de jogo ≈ %s min reais na estrada, %s parado", "%s game h ≈ %s real min on the road, %s standing"),
                      Num(length / 60.0, 1), Num(length / 19.0, 0), Num(length / 3.0, 0));
    else
        std::snprintf(out, n, Tr("%s h no relógio do PC", "%s h on the PC's clock"), Num(length / 60.0, 1));
}

// Seven day chips and a menu of the usual sets.
void SchedDaysRow(sim::RainSlot& s, bool* done) {
    ImGui::PushID("days");
    const ImVec2 o = RowBegin();
    bool hov = false;
    Label(o, Tr("Dias", "Days"), false, false, hov, 60.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    for (int d = 0; d < 7; ++d) {
        const ImVec2 a = o + Px(64.0f + 44.0f * static_cast<float>(d), 3.0f), b = a + Px(40, 26);
        ImGui::PushID(d);
        ImGui::SetCursorScreenPos(a);
        if (ImGui::InvisibleButton("##day", b - a)) {
            s.days = static_cast<std::uint8_t>(s.days ^ (1u << d));
            *done = true;
        }
        const bool hv = ImGui::IsItemHovered(), on = (s.days & (1u << d)) != 0;
        if (HoverTip()) hov = true;
        ImGui::PopID();
        dl->AddRectFilled(a, b, Cl(on ? pal::kAuto : (hv ? pal::kHover : pal::kControl), on ? 0.85f : 1.0f), Px(6));
        if (!on) dl->AddRect(a, b, Cl(pal::kLineCard), Px(6), Thin());
        TxtCentered(dl, (a + b) * 0.5f, FontRole::Display, 12, on ? pal::kOnLight : (hv ? pal::kText : pal::kText2), SchedDayShort(d));
    }
    const ImVec2 ma = o + Px(374, 3), mb = ma + Px(72, 26);
    ImGui::SetCursorScreenPos(ma);
    if (ImGui::InvisibleButton("##sets", mb - ma)) ImGui::OpenPopup("##daysets");
    const bool mh = ImGui::IsItemHovered();
    if (HoverTip()) hov = true;
    dl->AddRectFilled(ma, mb, Cl(mh ? pal::kHover : pal::kControl), Px(6));
    dl->AddRect(ma, mb, Cl(pal::kLineCard), Px(6), Thin());
    TxtCentered(dl, (ma + mb) * 0.5f - Px(6, 0), FontRole::Display, 11, pal::kText2, Tr("DIAS", "DAYS"));
    DrawChevron(dl, ImVec2(mb.x - Px(12), (ma.y + mb.y) * 0.5f), false, pal::kText2);
    if (BeginMenuPopup("##daysets")) {
        if (ImGui::MenuItem(Tr("Todos os dias", "Every day"))) s.days = sim::kAllDays, *done = true;
        if (ImGui::MenuItem(Tr("Dias úteis", "Weekdays"))) s.days = sim::kWeekdays, *done = true;
        if (ImGui::MenuItem(Tr("Fim de semana", "Weekend"))) s.days = sim::kWeekend, *done = true;
        EndMenuPopup();
    }
    if (hov && !ImGui::IsPopupOpen("##daysets"))
        Tip(Tr("Dias", "Days"), Tr("Os dias da semana em que esta chuva começa, no relógio da agenda.", "The days of the week this rain starts on, on the schedule's clock."));
    RowEnd(o);
    ImGui::PopID();
}

// The week: seven rows of 24 h, each rain's due hours (lighter: how far its start may move), the moment now.
void SchedWeekMap(const sim::RainSchedule& sc, const RuntimeStats::Schedule& st, float h) {
    const ImVec2 o = RowBegin();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float left = Px(34), top = Px(12), W = Px(kContentW) - left, rowH = (Px(h) - top) / 7.0f;
    auto X = [&](double minute) { return o.x + left + W * static_cast<float>(minute / sim::kDayMinutes); };
    for (int hr = 0; hr <= 24; hr += 6) {
        char t[4];
        std::snprintf(t, sizeof(t), "%d", hr);
        TxtCentered(dl, ImVec2(X(hr * 60.0), o.y + Px(5)), FontRole::UI, 11, pal::kText3, t);
    }
    for (int d = 0; d < 7; ++d) {
        const float y = o.y + top + rowH * static_cast<float>(d);
        Txt(dl, ImVec2(o.x, y + rowH * 0.5f - FontPx(FontRole::UI, 11) * 0.5f), FontRole::UI, 11, pal::kText3, SchedDayShort(d));
        dl->AddRectFilled(ImVec2(X(0), y + Px(1)), ImVec2(X(sim::kDayMinutes), y + rowH - Px(1)), Cl(pal::kControl), Px(2));
    }
    auto span = [&](int day, double a, double b, ImU32 col, float alpha) {
        // a..b in minutes from 00:00 of `day` (may run into the next or the previous day)
        for (int k = -1; k <= 1; ++k) {
            const double lo = std::max(a - k * sim::kDayMinutes, 0.0), hi = std::min(b - k * sim::kDayMinutes, static_cast<double>(sim::kDayMinutes));
            if (hi <= lo) continue;
            const int row = ((day + k) % 7 + 7) % 7;
            const float y = o.y + top + rowH * static_cast<float>(row);
            dl->AddRectFilled(ImVec2(X(lo), y + Px(1)), ImVec2(X(hi), y + rowH - Px(1)), Cl(col, alpha), Px(2));
        }
    };
    const int count = std::min(static_cast<int>(sc.slots.size()), sim::kMaxSlots);
    for (int i = 0; i < count; ++i) {
        const sim::RainSlot& s = sc.slots[static_cast<size_t>(i)];
        const ImU32 col = s.enabled ? Mix(pal::kTrack, pal::kAuto, 0.35f + 0.65f * static_cast<float>(s.intensity)) : pal::kStrong;
        for (int d = 0; d < 7; ++d) {
            if (!(s.days & (1u << d))) continue;
            const double a = s.start, b = s.start + s.DurationMinutes(), j = std::clamp(s.startJitter, 0, sim::kMaxJitterMinutes);
            if (s.enabled && j > 0) span(d, a - j, b + j, col, 0.30f);
            span(d, a, b, col, i == g_schedSel ? 1.0f : 0.80f);
        }
    }
    if (st.minutes >= 0.0 && st.weekday >= 0) {
        const double m = st.minutes - std::floor(st.minutes / sim::kDayMinutes) * sim::kDayMinutes;
        const float y = o.y + top + rowH * static_cast<float>(st.weekday);
        dl->AddLine(ImVec2(X(m), y - Px(2)), ImVec2(X(m), y + rowH + Px(2)), Cl(pal::kManual), Px(2));
    }
    RowEnd(o, h);
}

void PageSchedule(Plugin& p, Edits&, const Live&) {
    sim::RainSchedule& sc = p.MutableSchedule();
    const RuntimeStats::Schedule& st = p.Stats().schedule;
    bool done = false;
    if (g_schedSel >= static_cast<int>(sc.slots.size())) g_schedSel = static_cast<int>(sc.slots.size()) - 1;
    if (g_schedSel < 0 && !sc.slots.empty()) g_schedSel = 0;

    // Who drives the weather now, in the card's chip; what it does now and the next rain, in its readout.
    Chip chip = Chip::Off;
    const char* chipTip = nullptr;
    if (sc.enabled && std::strcmp(st.state, "off") != 0) { // ("off" with the schedule on: the mod's master switch is off)
        if (!std::strcmp(st.state, "suspended: multiplayer")) chip = Chip::Multiplayer;
        else if (!std::strcmp(st.state, "no console")) chip = Chip::NoConsole;
        else if (!std::strcmp(st.state, "waiting for the game")) chip = Chip::NoData;
        else if (!std::strcmp(st.state, "player override")) {
            chip = Chip::Manual;
            chipTip = Tr("Um tempo escolhido à mão vale até a próxima mudança da agenda.", "A weather chosen by hand stands until the schedule's next change.");
        } else {
            chip = Chip::InUse;
            chipTip = Tr("A agenda comanda o clima do jogo.", "The schedule drives the game's weather.");
        }
    }
    char now[96] = "", next[96] = "", readout[200] = "";
    if (sc.enabled && st.minutes >= 0.0) {
        switch (static_cast<sim::SchedulePhase>(st.phase)) {
        case sim::SchedulePhase::Clouds: std::snprintf(now, sizeof(now), "%s", Tr("Agora: céu fechando", "Now: clouds coming")); break;
        case sim::SchedulePhase::Rising:
        case sim::SchedulePhase::Raining: std::snprintf(now, sizeof(now), Tr("Agora: chovendo %s", "Now: raining %s"), Num(st.intensity, 2)); break;
        case sim::SchedulePhase::Falling: std::snprintf(now, sizeof(now), "%s", Tr("Agora: diminuindo", "Now: easing off")); break;
        case sim::SchedulePhase::Clearing: std::snprintf(now, sizeof(now), "%s", Tr("Agora: céu abrindo", "Now: clearing up")); break;
        default: std::snprintf(now, sizeof(now), "%s", Tr("Agora: seco", "Now: dry")); break;
        }
        if (const auto u = p.ScheduleNext(false)) {
            char hm[8];
            SchedHhMm(hm, sizeof(hm), u->nominal - static_cast<double>(u->day) * sim::kDayMinutes);
            if (u->chance < 100)
                std::snprintf(next, sizeof(next), Tr("próxima: %s ~%s (%d%%)", "next: %s ~%s (%d%%)"), SchedDayShort(sim::WeekdayOf(u->day)), hm, u->chance);
            else
                std::snprintf(next, sizeof(next), Tr("próxima: %s ~%s", "next: %s ~%s"), SchedDayShort(sim::WeekdayOf(u->day)), hm);
        }
        std::snprintf(readout, sizeof(readout), "%s%s%s", now, next[0] ? " \xC2\xB7 " : "", next);
    }

    if (BeginCard("##card.schedule.list", 0, 0, 298, Tr("AGENDA DE CHUVA", "RAIN SCHEDULE"), chip, readout, chipTip)) {
        // The switch, the clock, the way back from a weather chosen by hand.
        {
            ImGui::PushID("on");
            const ImVec2 o = RowBegin();
            bool hov = false;
            if (Label(o, Tr("Agenda ligada", "Schedule on"), false, false, hov, 140.0f)) {
                sc.enabled = !sc.enabled;
                done = true;
            }
            ImGui::SetCursorScreenPos(o + Px(144, 6));
            if (Switch("##v", &sc.enabled, Tone::Manual, false, &hov)) done = true;
            if (hov)
                Tip(Tr("Agenda ligada", "Schedule on"),
                    Tr("Ligada, a agenda comanda o clima do jogo: chove nos horários das chuvas abaixo e fica seco fora deles. Só em um jogador; "
                       "nunca no TruckersMP nem no Convoy.",
                       "When on, the schedule drives the game's weather: it rains at the hours of the rains below and stays dry outside them. "
                       "Single player only; never in TruckersMP or Convoy."));
            ImGui::SetCursorScreenPos(o + Px(196, 2));
            static const char* kClock[2];
            kClock[0] = Tr("JOGO", "GAME");
            kClock[1] = "PC";
            bool clockHov = false;
            const int pick = Seg(kClock, 2, sc.clock == sim::ScheduleClock::Pc ? 1 : 0, 150.0f, nullptr, false, &clockHov);
            if (pick >= 0 && (pick == 1) != (sc.clock == sim::ScheduleClock::Pc)) {
                sc.clock = pick == 1 ? sim::ScheduleClock::Pc : sim::ScheduleClock::Game;
                done = true;
            }
            if (clockHov)
                Tip(Tr("Relógio", "Clock"),
                    Tr("JOGO: o relógio do jogo, o da tela dele (dormir, balsa e trem avançam junto). PC: o relógio do computador, em minutos "
                       "reais; não acompanha o dia e a noite do jogo.",
                       "GAME: the game's clock, the one on its screen (sleeping, ferries and trains move it on). PC: this computer's clock, in "
                       "real minutes; it does not follow the game's day and night."));
            if (st.overrideUntil >= 0.0) {
                const ImVec2 ra = o + Px(356, 2), rb = ra + Px(90, 28);
                ImGui::SetCursorScreenPos(ra);
                if (ImGui::InvisibleButton("##resume", rb - ra)) p.ResumeSchedule();
                const bool rh = ImGui::IsItemHovered();
                ImDrawList* dl = ImGui::GetWindowDrawList();
                dl->AddRectFilled(ra, rb, Cl(rh ? pal::kHover : pal::kControl), Px(6));
                dl->AddRect(ra, rb, Cl(pal::kManual, 0.8f), Px(6), Thin());
                TxtCentered(dl, (ra + rb) * 0.5f, FontRole::Display, 11, pal::kManual, Tr("RETOMAR", "RESUME"));
                if (HoverTip())
                    Tip(Tr("Retomar a agenda", "Resume the schedule"),
                        Tr("Um tempo foi escolhido à mão; ele valeria até a próxima mudança da agenda. Clique para a agenda voltar a mandar agora.",
                           "A weather was chosen by hand; it would stand until the schedule's next change. Click to give the weather back to the "
                           "schedule now."));
            }
            RowEnd(o);
            ImGui::PopID();
        }
        SchedWeekMap(sc, st, 84.0f);
        ImGui::Dummy(Px(1, 4));
        // The rains: one line each; a click picks it for the editor.
        const ImVec2 lo = RowBegin();
        const float listH = 298.0f - 42.0f - 32.0f - 84.0f - 4.0f - 4.0f - 26.0f - 4.0f; // (card 298 = 42 + its rows)
        if (ImGui::BeginChild("##slots", Px(kContentW, listH), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar)) {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            if (sc.slots.empty())
                Txt(dl, ImGui::GetCursorScreenPos() + Px(0, 6), FontRole::UI, 14, pal::kText3, Tr("Nenhuma chuva na agenda.", "No rain in the schedule."));
            int remove = -1;
            for (int i = 0; i < static_cast<int>(sc.slots.size()); ++i) {
                sim::RainSlot& s = sc.slots[static_cast<size_t>(i)];
                ImGui::PushID(i);
                const ImVec2 a = ImGui::GetCursorScreenPos(), b = a + Px(kContentW - 8, 25);
                ImGui::SetCursorScreenPos(a + Px(26, 0));
                if (ImGui::InvisibleButton("##pick", ImVec2(b.x - a.x - Px(26 + 30), b.y - a.y))) g_schedSel = i;
                const bool hv = ImGui::IsItemHovered();
                if (i == g_schedSel || hv) dl->AddRectFilled(a, b, Cl(i == g_schedSel ? pal::kActive : pal::kHover), Px(5));
                ImGui::SetCursorScreenPos(a + Px(4, 4));
                if (ImGui::InvisibleButton("##on", Px(18, 18))) {
                    s.enabled = !s.enabled;
                    done = true;
                }
                if (HoverTip()) Tip(nullptr, Tr("Liga ou desliga esta chuva.", "Switches this rain on or off."));
                dl->AddCircleFilled(a + Px(13, 12.5f), Px(5), Cl(s.enabled ? pal::kAuto : pal::kStrong));
                char days[64], line[128], a1[8], a2[8], times[24];
                SchedDaysText(days, sizeof(days), s.days);
                std::snprintf(line, sizeof(line), "%s \xC2\xB7 %s", s.name.empty() ? SchedKindName(s.kind) : s.name.c_str(), days);
                SchedHhMm(a1, sizeof(a1), s.start);
                SchedHhMm(a2, sizeof(a2), s.end);
                std::snprintf(times, sizeof(times), "%s\xE2\x80\x93%s", a1, a2);
                TxtFit(dl, a + Px(28, 12.5f) - ImVec2(0, FontPx(FontRole::UI, 14) * 0.5f), FontRole::UI, 14, s.enabled ? pal::kText : pal::kText3, line, Px(270));
                TxtRight(dl, ImVec2(b.x - Px(34), a.y + Px(12.5f) - FontPx(FontRole::Num, 14) * 0.5f), FontRole::Num, 14, s.enabled ? pal::kText2 : pal::kText3, times);
                ImGui::SetCursorScreenPos(ImVec2(b.x - Px(26), a.y + Px(2)));
                // (one click deletes it - the user, 2026-11-17: the two-click delete never deleted, its armed state was cleared under the
                // tooltip; "coloca pra ser só 1 click e pronto")
                if (ImGui::InvisibleButton("##del", Px(22, 22))) remove = i;
                const bool dh = ImGui::IsItemHovered();
                if (HoverTip()) Tip(nullptr, Tr("Excluir esta chuva.", "Delete this rain."));
                DrawCross(dl, ImVec2(b.x - Px(15), a.y + Px(13)), dh ? pal::kFault : pal::kText3);
                ImGui::SetCursorScreenPos(ImVec2(a.x, b.y + Px(1)));
                ImGui::Dummy(Px(1, 1));
                ImGui::PopID();
            }
            if (remove >= 0) {
                sc.slots.erase(sc.slots.begin() + remove);
                if (g_schedSel >= remove) g_schedSel = std::max(0, g_schedSel - 1);
                done = true;
            }
            // (the list scrolls with the mouse wheel when it holds more than it shows)
        }
        ImGui::EndChild();
        ImGui::SetCursorScreenPos(lo + Px(0, listH + 4));
        {
            const ImVec2 a = RowBegin(), b = a + Px(150, 26);
            const bool full = static_cast<int>(sc.slots.size()) >= sim::kMaxSlots;
            if (full) ImGui::BeginDisabled();
            ImGui::SetCursorScreenPos(a);
            if (ImGui::InvisibleButton("##add", b - a)) {
                sim::RainSlot s;
                s.id = sim::MakeSlotId(static_cast<std::uint64_t>(ImGui::GetTime() * 1000.0) ^ (static_cast<std::uint64_t>(sc.slots.size()) << 40));
                const double m = st.minutes >= 0.0 ? st.minutes - std::floor(st.minutes / sim::kDayMinutes) * sim::kDayMinutes : 17 * 60.0;
                s.start = (static_cast<int>(m) / 60 + 1) % 24 * 60;
                s.end = (s.start + 120) % sim::kDayMinutes;
                s.days = st.weekday >= 0 ? static_cast<std::uint8_t>(1u << st.weekday) : sim::kAllDays;
                s.kind = sim::RainKind::Steady;
                s.intensity = sim::ShapeOf(s.kind).suggestedIntensity;
                s.startJitter = 30;
                sc.slots.push_back(s);
                g_schedSel = static_cast<int>(sc.slots.size()) - 1;
                done = true;
            }
            const bool ah = ImGui::IsItemHovered();
            if (HoverTip())
                Tip(nullptr, Tr("Cria uma chuva contínua hoje, na próxima hora cheia, por 2 horas. Ajuste no editor à direita.",
                                "Adds a steady rain today at the next full hour, for 2 hours. Adjust it in the editor on the right."));
            if (full) ImGui::EndDisabled();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(a, b, Cl(ah ? pal::kHover : pal::kControl), Px(6));
            dl->AddRect(a, b, Cl(pal::kLineCard), Px(6), Thin());
            TxtCentered(dl, (a + b) * 0.5f, FontRole::Display, 12, pal::kText, Tr("+ NOVA CHUVA", "+ NEW RAIN"));
            RowEnd(a, 26.0f);
        }
    }
    EndCard();

    // The editor of the rain picked on the left.
    sim::RainSlot* s = g_schedSel >= 0 && g_schedSel < static_cast<int>(sc.slots.size()) ? &sc.slots[static_cast<size_t>(g_schedSel)] : nullptr;
    char lengthText[160] = "";
    if (s) SchedLengthText(lengthText, sizeof(lengthText), *s, sc.clock == sim::ScheduleClock::Game);
    if (BeginCard("##card.schedule.edit", kCol2, 0, 298, Tr("CHUVA", "RAIN"), Chip::None, lengthText)) {
        if (!s) {
            TextBlock(Tr("Escolha uma chuva à esquerda, ou crie uma com + NOVA CHUVA.", "Pick a rain on the left, or add one with + NEW RAIN."), 40.0f);
        } else {
            SchedDaysRow(*s, &done);
            SchedTimeRow(*s, sc.clock == sim::ScheduleClock::Game, &done);
            {
                ImGui::PushID("kind");
                const ImVec2 o = RowBegin();
                bool hov = false;
                Label(o, Tr("Tipo", "Kind"), false, false, hov, 92.0f);
                ImGui::SetCursorScreenPos(o + Px(102, 2));
                static const char* kKinds[4];
                kKinds[0] = Tr("GAROA", "DRIZZLE");
                kKinds[1] = Tr("CONTÍNUA", "STEADY");
                kKinds[2] = Tr("PANCADA", "SHOWER");
                kKinds[3] = Tr("TEMPESTADE", "THUNDERSTORM"); // (not "STORM": its Russian row reads like a shower's)
                const int k = Seg(kKinds, 4, static_cast<int>(s->kind), 344.0f, nullptr, false, &hov);
                if (k >= 0 && k != static_cast<int>(s->kind)) {
                    s->kind = static_cast<sim::RainKind>(k);
                    s->intensity = sim::ShapeOf(s->kind).suggestedIntensity; // the kind's usual strength; the slider below changes it
                    done = true;
                }
                if (hov)
                    Tip(Tr("Tipo", "Kind"),
                        Tr("Garoa: fina e longa. Contínua: chega devagar e dura horas. Pancada: começa de repente, forte no começo, termina fraca. "
                           "Tempestade: a mais forte, pico no primeiro terço. O céu fecha antes de cada uma e abre depois.",
                           "Drizzle: fine and long. Steady: comes slowly and lasts hours. Shower: starts suddenly, strong at first, ends light. "
                           "Storm: the strongest, peaking in the first third. The sky closes before each and opens after."));
                RowEnd(o);
                ImGui::PopID();
            }
            char pill[32];
            float v = static_cast<float>(s->intensity);
            std::snprintf(pill, sizeof(pill), "%s", Num(v, 2));
            SchedSlider("int", Tr("Intensidade", "Intensity"),
                        Tr("O nível no pico, na escala do plugin (0,10 garoa, 0,30 fraca, 0,50 moderada, 0,75 forte, 1 tempestade); a chuva oscila em volta dele.",
                           "The level at the peak, on the plugin's scale (0.10 drizzle, 0.30 light, 0.50 moderate, 0.75 heavy, 1 storm); the rain swings around it."),
                        &v, 0.05f, 1.0f, 0.05f, pill, &done);
            s->intensity = v;
            v = static_cast<float>(s->startJitter);
            std::snprintf(pill, sizeof(pill), "\xC2\xB1%s min", Num(v, 0));
            SchedSlider("jit", Tr("Variação do início", "Start spread"),
                        Tr("Quantos minutos o início pode mudar, para mais e para menos, a cada dia. Mais provável perto da hora marcada.",
                           "How many minutes the start may move, earlier or later, each day. Most likely near the set time."),
                        &v, 0.0f, 180.0f, 5.0f, pill, &done);
            s->startJitter = static_cast<int>(std::lround(v));
            v = static_cast<float>(s->durationJitter);
            std::snprintf(pill, sizeof(pill), "\xC2\xB1%s min", Num(v, 0));
            SchedSlider("djit", Tr("Variação da duração", "Length spread"),
                        Tr("Quantos minutos a duração pode mudar, para mais e para menos, a cada dia.", "How many minutes the length may change, longer or shorter, each day."),
                        &v, 0.0f, 180.0f, 5.0f, pill, &done);
            s->durationJitter = static_cast<int>(std::lround(v));
            v = static_cast<float>(s->intensityJitter * 100.0);
            std::snprintf(pill, sizeof(pill), "\xC2\xB1%s %%", Num(v, 0));
            SchedSlider("ijit", Tr("Variação da força", "Strength spread"),
                        Tr("Quanto o nível no pico pode mudar, para mais e para menos, a cada dia.", "How much the peak level may change, up or down, each day."),
                        &v, 0.0f, 50.0f, 5.0f, pill, &done);
            s->intensityJitter = v / 100.0;
            v = static_cast<float>(s->chance);
            std::snprintf(pill, sizeof(pill), "%s %%", Num(v, 0));
            SchedSlider("chance", Tr("Chance", "Chance"),
                        Tr("Em quantos por cento dos dias marcados esta chuva acontece. O painel não diz se a de hoje vem.",
                           "On what share of its days this rain happens. The panel does not tell whether today's will come."),
                        &v, 10.0f, 100.0f, 5.0f, pill, &done);
            s->chance = static_cast<int>(std::lround(v));
        }
    }
    EndCard();
    if (done) {
        g_saveOk = p.SaveSchedule();
        g_savedAt = ImGui::GetTime();
    }
}

constexpr Page kPages[] = {
    {"rain", "CHUVA", "RAIN", PageRain},
    {"graphics", "GRÁFICOS", "GRAPHICS", PageGraphics},
    {"water", "ÁGUA", "WATER", PageWater},
    {"wind", "VENTO E AR", "WIND & AIR", PageWind},
    {"wipers", "LIMPADORES", "WIPERS", PageWipers},
    {"glass", "VIDROS", "GLASS", PageGlass},
    {"climate", "CLIMA", "CLIMATE", PageClimate},
    {"schedule", "AGENDA", "SCHEDULE", PageSchedule},
    {"system", "SISTEMA", "SYSTEM", PageSystem},
    {"diagnostics", "DIAGNÓSTICO", "DIAGNOSTICS", PageDiagnostics},
};
static_assert(std::size(kPages) == kPageTabs);
constexpr int kPageCount = kPageTabs + 1; // + the collapsed mode ("compact")

const Page& PageAt(int i) { return kPages[std::clamp(i, 0, kPageTabs - 1)]; }

// ---------------------------------------------------------------------------------------------------------------------
// Header

void DrawBrand(ImDrawList* dl, const Live& L, float centerY) {
    const ImVec2 o = At(16, centerY - 11);
    auto P = [&](float x, float y) { return o + Px(x, y); };
    dl->PathArcTo(P(11, 17), Px(9), IM_PI, 2.0f * IM_PI);
    dl->PathStroke(Cl(pal::kText2), Px(1.6f));
    dl->AddLine(P(11, 17), P(11, 17) + ImVec2(std::cos(-0.35f * IM_PI), std::sin(-0.35f * IM_PI)) * Px(9), Cl(pal::kText), Px(2));
    dl->AddCircleFilled(P(11, 17), Px(1.5f), Cl(pal::kText));
    DropShape(dl, P(5.5f, 9), Px(3.4f), Px(6), L.rain.chip == Chip::Off ? pal::kStrong : L.rain.color);
    const float y = At(0, centerY).y - FontPx(FontRole::Display, 17) * 0.5f;
    Txt(dl, ImVec2(At(46, 0).x, y), FontRole::Display, 17, pal::kText2, "REALISTIC");
    Txt(dl, ImVec2(At(46, 0).x + TextSize(FontRole::Display, 17, "REALISTIC ").x, y), FontRole::Display, 17, pal::kText, "RAIN");
}

bool IconButton(const char* id, ImVec2 pos, bool danger) {
    ImGui::SetCursorScreenPos(pos);
    const bool pressed = ImGui::InvisibleButton(id, Px(32, 32));
    const bool hv = ImGui::IsItemHovered(), ac = ImGui::IsItemActive();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (hv || ac) dl->AddRectFilled(pos, pos + Px(32, 32), danger ? Cl(pal::kFault, ac ? 0.26f : 0.18f) : Cl(pal::kWhite, ac ? 0.10f : 0.06f), Px(6));
    return pressed;
}

// "PADRÕES" after the tabs: a menu to set the open tab (or all) aside for the defaults - the user's values are kept -
// and to reset the tab for good (after a confirmation).
const char* DefaultsLabel(bool on) { return on ? Tr("PADRÃO ATIVO", "DEFAULTS ON") : Tr("PADRÕES", "DEFAULTS"); }
float DefaultsButtonWidth() {
    const float w = std::max(TextSize(FontRole::Display, 12, DefaultsLabel(false)).x, TextSize(FontRole::Display, 12, DefaultsLabel(true)).x);
    return w + Px(10 + 12 + 6 + 10);
}

// A switch row inside a menu: label (and a hint below it) on the left, switch on the right.
bool MenuSwitch(const char* id, const char* label, const char* hint, bool* v, bool enabled) {
    const ImVec2 o = ImGui::GetCursorScreenPos();
    const float w = Px(360);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (!enabled) ImGui::BeginDisabled();
    ImGui::SetCursorScreenPos(o + ImVec2(w - Px(36), Px(2)));
    const bool pressed = Switch(id, v, Tone::Auto, false);
    if (!enabled) ImGui::EndDisabled();
    const float a = enabled ? 1.0f : 0.5f;
    Txt(dl, o, FontRole::UISemibold, 15, Mix(pal::kText, pal::kWindow, 1.0f - a), label);
    float h = Px(22);
    if (hint && *hint) {
        dl->AddText(FontOf(FontRole::UI), FontPx(FontRole::UI, 13), ImFloor(o + Px(0, 22)), Cl(pal::kText3), hint, nullptr, w - Px(48));
        h += FontOf(FontRole::UI)->CalcTextSizeA(FontPx(FontRole::UI, 13), FLT_MAX, w - Px(48), hint).y + Px(2);
    }
    ImGui::SetCursorScreenPos(o);
    ImGui::Dummy(ImVec2(w, h));
    return pressed;
}

void DrawDefaultsButton(Plugin& p, Edits& e, float x, std::uint32_t defaultTabs) {
    Config& c = p.MutableConfig();
    const bool tabCanDefault = g_page < kDefaultTabCount;
    const bool on = tabCanDefault && ((defaultTabs >> g_page) & 1u);
    const char* tab = PageAt(g_page).Label();
    const ImVec2 a(x, g_w0.y + Px(8)), b(x + DefaultsButtonWidth(), g_w0.y + Px(36));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::PushID("defaults");
    ImGui::SetCursorScreenPos(a);
    if (ImGui::InvisibleButton("##btn", b - a)) {
        g_confirmReset = false;
        ImGui::OpenPopup("##menu");
    }
    const bool hv = ImGui::IsItemHovered(), ac = ImGui::IsItemActive();
    if (on) {
        dl->AddRectFilled(a, b, Cl(pal::kAuto, hv ? 0.22f : 0.14f), Px(6));
        dl->AddRect(a, b, Cl(pal::kAuto, 0.55f), Px(6), Thin());
    } else {
        dl->AddRectFilled(a, b, Cl(ac ? pal::kActive : (hv ? pal::kHover : pal::kControl)), Px(6));
        dl->AddRect(a, b, Cl(hv ? pal::kStrong : pal::kLineCard), Px(6), Thin());
    }
    const ImU32 fg = on ? pal::kAuto : (hv ? pal::kText : pal::kText2);
    DrawRestoreIcon(dl, a + Px(10 + 6, 14), fg);
    Txt(dl, ImVec2(a.x + Px(10 + 12 + 6), a.y + (Px(28) - FontPx(FontRole::Display, 12)) * 0.5f), FontRole::Display, 12, fg, DefaultsLabel(on));
    if (HoverTip()) {
        char body[480];
        if (on)
            std::snprintf(body, sizeof(body),
                          Tr("A aba %s está usando os valores padrão. Seus ajustes continuam salvos e voltam a valer ao desativar.",
                             "The %s tab is using the default values. Your settings remain saved and apply again when you turn this off."),
                          tab);
        else
            std::snprintf(body, sizeof(body), "%s",
                          Tr("Use os valores padrão nesta aba ou em todas, sem perder seus ajustes, ou redefina a aba.",
                             "Use the default values on this tab or on all tabs without losing your settings, or reset the tab."));
        Tip(Tr("Padrões", "Defaults"), body);
    }

    ImGui::SetNextWindowPos(ImVec2(b.x, b.y + Px(6)), ImGuiCond_Appearing, ImVec2(1.0f, 0.0f));
    if (BeginMenuPopup("##menu")) {
        std::uint32_t mask = defaultTabs;
        const std::uint32_t all = (1u << kDefaultTabCount) - 1u;
        bool tabOn = on, allOn = (mask & all) == all;
        char label[192];
        std::snprintf(label, sizeof(label), Tr("Usar os padrões na aba %s", "Use defaults on the %s tab"), tab);
        if (MenuSwitch("##tab", label,
                       tabCanDefault ? Tr("Seus ajustes desta aba ficam guardados e deixam de valer enquanto esta opção estiver ligada. "
                                          "O mod usa os valores padrão, que acompanham o jogo.",
                                          "Your settings on this tab are kept but not applied while this is on. The mod uses the default "
                                          "values, which follow the game.")
                                     : Tr("Esta aba não tem ajustes de simulação.", "This tab has no simulation settings."),
                       &tabOn, tabCanDefault)) {
            mask = tabOn ? (mask | (1u << g_page)) : (mask & ~(1u << g_page));
            SetDefaultTabsMask(c, mask);
            e.save = true;
        }
        if (MenuSwitch("##all", Tr("Usar os padrões em todas as abas", "Use defaults on all tabs"),
                       Tr("O mesmo para as abas CHUVA, GRÁFICOS, ÁGUA, VENTO E AR, LIMPADORES e VIDROS.",
                          "The same for the RAIN, GRAPHICS, WATER, WIND & AIR, WIPERS and GLASS tabs."),
                       &allOn, true)) {
            SetDefaultTabsMask(c, allOn ? all : 0u);
            e.save = true;
        }
        ImGui::Separator();
        const int n = CountChangedOnPage(c, g_page);
        if (!g_confirmReset) {
            char item[192];
            if (n == 1) std::snprintf(item, sizeof(item), Tr("Redefinir a aba %s (1 alteração)…", "Reset the %s tab (1 change)…"), tab);
            else std::snprintf(item, sizeof(item), Tr("Redefinir a aba %s (%d alterações)…", "Reset the %s tab (%d changes)…"), tab, n);
            if (n == 0) ImGui::BeginDisabled();
            if (Button2(item, 360)) g_confirmReset = true;
            if (n == 0) ImGui::EndDisabled();
        } else {
            char q[400];
            std::snprintf(q, sizeof(q),
                          Tr("Redefinir os ajustes da aba %s? Os valores salvos serão substituídos pelos padrões.",
                             "Reset the settings on the %s tab? The saved values will be replaced by the defaults."),
                          tab);
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + Px(360));
            ImGui::TextUnformatted(q);
            ImGui::PopTextWrapPos();
            if (Button2(Tr("Redefinir", "Reset"), 176)) {
                RestorePageDefaults(c, g_page);
                e.save = true;
                g_confirmReset = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (Button2(Tr("Cancelar", "Cancel"), 176)) g_confirmReset = false;
        }
        EndMenuPopup();
    }
    ImGui::PopID();
}

void DrawTabs(Plugin& p, Edits& e, std::uint32_t defaultTabs) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float fs = 15.0f, pad = 10.0f, sum = 0.0f;
    for (const Page& pg : kPages) sum += TextSize(FontRole::Display, fs, pg.Label()).x;
    // Up to the defaults button, which ends before the save indicator's longest text (from x 1030).
    const float avail = Px(1024 - 8 - 208) - DefaultsButtonWidth();
    if (sum + Px(2 * pad) * static_cast<float>(kPageTabs) > avail) pad = std::max(6.0f, (avail - sum) / (2.0f * static_cast<float>(kPageTabs)) / Scale());
    if (sum + Px(2 * pad) * static_cast<float>(kPageTabs) > avail) {
        fs = 14.0f;
        sum = 0.0f;
        for (const Page& pg : kPages) sum += TextSize(FontRole::Display, fs, pg.Label()).x;
    }
    float x = At(208, 0).x;
    float lineX = 0.0f, lineW = 0.0f;
    for (int i = 0; i < kPageTabs; ++i) {
        const char* label = kPages[i].Label();
        const float tw = TextSize(FontRole::Display, fs, label).x, w = tw + Px(2 * pad);
        ImGui::PushID(i);
        ImGui::SetCursorScreenPos(ImVec2(x, g_w0.y));
        if (ImGui::InvisibleButton("##tab", ImVec2(w, Px(kHeadH)))) {
            g_page = i;
            g_confirmReset = false;
        }
        const bool hv = ImGui::IsItemHovered();
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
            g_ctxTab = i;
            ImGui::OpenPopup("##tabctx");
        }
        ImGui::PopID();
        const bool active = g_page == i;
        const bool defaulted = i < kDefaultTabCount && ((defaultTabs >> i) & 1u);
        if (hv && !active) dl->AddRectFilled(ImVec2(x, g_w0.y + Px(6)), ImVec2(x + w, g_w0.y + Px(kHeadH - 6)), Cl(pal::kWhite, 0.04f), Px(6));
        const ImU32 col = defaulted ? (active || hv ? pal::kAuto : Mix(pal::kAuto, pal::kText2, 0.35f)) : (active || hv ? pal::kText : pal::kText2);
        Txt(dl, ImVec2(x + Px(pad), g_w0.y + Px(22) - FontPx(FontRole::Display, fs) * 0.5f), FontRole::Display, fs, col, label);
        if (!defaulted && CountChangedOnPage(p.MutableConfig(), i) > 0)
            dl->AddCircleFilled(ImVec2(x + w - Px(pad) + Px(4), g_w0.y + Px(15)), Px(2), Cl(pal::kText3));
        if (active) {
            lineX = x + Px(pad) - Px(4);
            lineW = tw + Px(8);
        }
        x += w;
    }
    if (g_tabLineX < 0.0f) {
        g_tabLineX = lineX;
        g_tabLineW = lineW;
    }
    DrawDefaultsButton(p, e, x + Px(8), defaultTabs);
    g_tabsEndX = x + Px(8) + DefaultsButtonWidth();
    g_tabLineX = Approach(g_tabLineX, lineX, 0.08f);
    g_tabLineW = Approach(g_tabLineW, lineW, 0.08f);
    const bool activeDefaulted = g_page < kDefaultTabCount && ((defaultTabs >> g_page) & 1u);
    dl->AddRectFilled(ImVec2(g_tabLineX, g_w0.y + Px(41)), ImVec2(g_tabLineX + g_tabLineW, g_w0.y + Px(44)), Cl(activeDefaulted ? pal::kAuto : pal::kFill), Px(1.5f));

    if (BeginMenuPopup("##tabctx")) {
        Config& c = p.MutableConfig();
        const int n = CountChangedOnPage(c, g_ctxTab);
        char item[192];
        if (n == 1) std::snprintf(item, sizeof(item), "%s", Tr("Redefinir esta aba (1 alteração)", "Reset this tab (1 change)"));
        else std::snprintf(item, sizeof(item), Tr("Redefinir esta aba (%d alterações)", "Reset this tab (%d changes)"), n);
        if (ImGui::MenuItem(item, nullptr, false, n > 0)) {
            RestorePageDefaults(c, g_ctxTab);
            e.save = true;
        }
        EndMenuPopup();
    }
}

// The header's status text (save indicator) must fit between the defaults button and the MOD switch whatever the language:
// the font size steps down from 12 to 9 until it fits `room`, then TxtFit cuts it. Returns the width drawn.
float DrawStatusRight(ImDrawList* dl, float right, float cy, ImU32 col, const char* text, float room) {
    float size = 12.0f;
    while (size > 9.0f && TextSize(FontRole::Display, size, text).x > room) size -= 1.0f;
    const float w = std::min(TextSize(FontRole::Display, size, text).x, room);
    TxtFit(dl, ImVec2(right - w, cy - FontPx(FontRole::Display, size) * 0.5f), FontRole::Display, size, col, text, w);
    return w;
}

// Right group: save indicator, MOD switch, collapse, close. Returns true when close was clicked.
bool DrawHeaderRight(Plugin& p, Edits& e) {
    Config& c = p.MutableConfig();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const double now = ImGui::GetTime();
    const float cy = At(0, 22).y;
    // Save indicator, ending at x 1112.
    const float right = At(1112, 0).x;
    const float room = std::max(Px(40), right - g_tabsEndX - Px(10)); // between the defaults button and the MOD switch
    if (!g_saveOk) {
        const char* text = Tr("FALHA", "FAILED"); // short: the tooltip says what failed
        const float w = DrawStatusRight(dl, right, cy, pal::kFault, text, room - Px(21));
        DrawAlert(dl, ImVec2(right - w - Px(10), cy), Px(11), pal::kFault);
        if (ImGui::IsMouseHoveringRect(ImVec2(right - w - Px(18), cy - Px(10)), ImVec2(right, cy + Px(10))) && ImGui::IsWindowHovered())
            Tip(Tr("Falha ao salvar", "Save failed"), p.Stats().lastError.c_str());
    } else if (now - g_savedAt < 1.5) {
        const float a = static_cast<float>(std::clamp((1.5 - (now - g_savedAt)) / 0.4, 0.0, 1.0));
        const char* text = Tr("SALVO", "SAVED");
        const float w = DrawStatusRight(dl, right, cy, Mix(pal::kOk, pal::kWindow, 1.0f - a), text, room - Px(21));
        DrawCheck(dl, ImVec2(right - w - Px(11), cy), Mix(pal::kOk, pal::kWindow, 1.0f - a));
    } else if (now - g_reloadedAt < 1.5) {
        DrawStatusRight(dl, right, cy, pal::kText, Tr("RECARREGADO", "RELOADED"), room);
    }
    // MOD switch.
    TxtRight(dl, ImVec2(At(1144, 0).x, cy - FontPx(FontRole::Display, 12) * 0.5f), FontRole::Display, 12, pal::kText2, "MOD");
    ImGui::PushID("header");
    ImGui::SetCursorScreenPos(At(1152, 12));
    bool hov = false;
    if (Switch("##mod", &c.enabled, Tone::Neutral, false, &hov)) e.save = true;
    if (hov) {
        const BoolField* f = FindField(&C::enabled);
        Tip(LabelOf(*f), TipOf(*f), Tr("Padrão: ligado · [General] Enabled", "Default: on · [General] Enabled"));
    }
    // Collapse.
    if (IconButton("##collapse", At(1200, 6), false)) g_compact = true;
    DrawChevron(dl, At(1216, 22), false, ImGui::IsItemHovered() ? pal::kText : pal::kText2);
    if (HoverTip()) Tip(nullptr, Tr("Recolher: mantém apenas a faixa com o estado ao vivo", "Collapse: keep only the live status strip"));
    // Close.
    const bool close = IconButton("##close", At(1236, 6), true);
    DrawCross(dl, At(1252, 22), ImGui::IsItemHovered() ? pal::kFault : pal::kText2);
    if (HoverTip()) {
        char tip[128];
        std::snprintf(tip, sizeof(tip), Tr("Fechar (Esc ou %s)", "Close (Esc or %s)"), HotkeyText(c));
        Tip(nullptr, tip);
    }
    ImGui::PopID();
    return close;
}

// Collapsed mode: five live cells.
bool DrawCompact(Plugin& p, const Live& L) {
    const RuntimeStats& s = p.Stats();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    struct Cell {
        const char* label;
        Icon icon;
        const Factor* f;
        int page;
    };
    const Cell cells[] = {{Tr("CHUVA", "RAIN"), Icon::Rain, &L.rain, kPageRain},
                          {Tr("COBERTURA", "COVER"), Icon::Cover, &L.cover, kPageRain},
                          {Tr("LIMPADORES", "WIPERS"), Icon::Wiper, &L.wipers, kPageWipers},
                          {Tr("MOVIMENTO", "MOTION"), Icon::Motion, &L.motion, kPageWind},
                          {Tr("VENTO", "WIND"), Icon::Wind, &L.wind, kPageWind}};
    const double wiperAngle = s.wiperArms > 0 ? s.wiperAngle[0] : -1e9;
    for (int i = 0; i < 5; ++i) {
        const float x = 208.0f + 184.0f * static_cast<float>(i);
        const Cell& cell = cells[i];
        ImGui::PushID(i);
        ImGui::SetCursorScreenPos(At(x, 4));
        if (ImGui::InvisibleButton("##cell", Px(180, 44))) {
            g_compact = false;
            g_page = cell.page;
        }
        if (ImGui::IsItemHovered()) dl->AddRectFilled(At(x, 4), At(x + 180, 48), Cl(pal::kWhite, 0.04f), Px(6));
        if (HoverTip()) Tip(cell.label, cell.f->tip, ChipMeaning(cell.f->chip));
        ImGui::PopID();
        if (i > 0) dl->AddLine(At(x - 2, 12), At(x - 2, 40), Cl(pal::kDivider), Thin());
        DrawLamp(dl, cell.icon, At(x + 8, 18), *cell.f, cell.icon == Icon::Wiper ? wiperAngle : -1e9);
        TxtFit(dl, At(x + 32, 9), FontRole::Display, 11, pal::kText2, cell.label, Px(144) - ChipWidth(cell.f->chip, true) - Px(6));
        DrawChip(dl, At(x + 176, 8) - ImVec2(ChipWidth(cell.f->chip, true), 0), cell.f->chip, true);
        TxtFit(dl, At(x + 32, 26), FontRole::UI, 15, pal::kText, cell.f->value, Px(144));
    }
    if (IconButton("##expand", At(1200, 10), false)) g_compact = false;
    DrawChevron(dl, At(1216, 26), true, ImGui::IsItemHovered() ? pal::kText : pal::kText2);
    if (HoverTip()) Tip(nullptr, Tr("Expandir o painel", "Expand the panel"));
    const bool close = IconButton("##close", At(1236, 10), true);
    DrawCross(dl, At(1252, 26), ImGui::IsItemHovered() ? pal::kFault : pal::kText2);
    return close;
}

// The language highlighted in the first-opening chooser: the Windows user interface language when it is one of the seven (and
// drawable), else English. The chooser's own texts follow it.
Lang g_chooserLang = Lang::En;
bool g_chooserInit = false;
Lang ChooserLang() {
    if (!g_chooserInit) {
        g_chooserInit = true;
        const Lang system = SystemLang();
        g_chooserLang = LanguageDrawable(system) ? system : Lang::En;
    }
    return g_chooserLang;
}

// First opening: the language is chosen before anything else ([General] Language is empty): a drop-down and a confirm button.
// Returns true to close.
bool DrawLanguageChooser(Plugin& p, Edits& e) {
    Config& c = p.MutableConfig();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cx = kChooserW * 0.5f;
    Txt(dl, At(24, 22), FontRole::Display, 17, pal::kText2, "REALISTIC");
    Txt(dl, At(24, 22) + ImVec2(TextSize(FontRole::Display, 17, "REALISTIC ").x, 0), FontRole::Display, 17, pal::kText, "RAIN");
    TxtCentered(dl, At(cx, 70), FontRole::UISemibold, 17, pal::kText, Tr("Escolha o idioma do painel", "Choose the panel language"));
    ImGui::SetCursorScreenPos(At(cx - 180, 94));
    Lang picked = g_chooserLang;
    if (LanguageDropdown("##chooser", g_chooserLang, 360, &picked)) g_chooserLang = picked;

    // Confirm: the filled button of the panel (light fill, dark text).
    const ImVec2 a = At(cx - 100, 146), b = a + Px(200, 34);
    ImGui::SetCursorScreenPos(a);
    if (ImGui::InvisibleButton("##confirm", b - a)) {
        c.language = LangSetting(g_chooserLang);
        e.save = true;
    }
    const bool hv = ImGui::IsItemHovered(), ac = ImGui::IsItemActive();
    dl->AddRectFilled(a, b, Cl(ac ? pal::kText2 : (hv ? pal::kWhite : pal::kFill)), Px(6));
    TxtCentered(dl, (a + b) * 0.5f - ImVec2(0, Px(1)), FontRole::UISemibold, 15, pal::kOnLight, Tr("Continuar", "Continue"));

    TxtCentered(dl, At(cx, 212), FontRole::UI, 13, pal::kText3, Tr("Você pode trocar depois em SISTEMA", "You can change it later under SYSTEM"));
    const bool close = IconButton("##close", At(kChooserW - 44, 12), true);
    DrawCross(dl, At(kChooserW - 28, 28), ImGui::IsItemHovered() ? pal::kFault : pal::kText2);
    return close;
}

// ---------------------------------------------------------------------------------------------------------------------
// Debug overlays (debug mode)

const char* CameraName(int t) {
    static const char* const names[] = {"debug", "behind", "interior", "bumper", "window", "cabin", "wheel", "top", "top_fixed", "tv", "side",
                                        "cinematic", "wander", "custom"};
    return (t >= 0 && t < static_cast<int>(std::size(names))) ? names[t] : "?";
}

void DrawStatsHud(Plugin& p) {
    const RuntimeStats& s = p.Stats();
    ImGui::SetNextWindowPos(Px(10, 10), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.75f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, Px(10, 6));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, Px(6));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, Px(6, 2));
    ImGui::Begin("##rr_stats", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                     ImGuiWindowFlags_NoNav);
    {
        FontScope font(FontRole::UI, 14); // popped before End: ImGui wants the window's font stack balanced
        ImGui::Text("RealisticRain  %s fps  CPU %s ms  GPU %s ms", FpsText(s, 0), Num(s.cpuPluginMs, 3), Num(s.gpuTotalMs, 3));
        ImGui::Text(Tr("gotas %u  chuva %s  cobertura %s  câmera %s  %s", "drops %u  rain %s  cover %s  camera %s  %s"), s.activeDrops,
                    Num(s.rainIntensity, 2), Num(s.coverFactor, 2), CameraName(s.gameCamera), s.injection.c_str());
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
}

// The fog's hint (Plugin::FogHintAlpha): a line near the top of the screen with the air conditioning's hotkey, while the panel is
// closed.
void DrawFogHint(Plugin& p) {
    const float a = p.FogHintAlpha();
    const ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.12f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.78f);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, a);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, Px(16, 10));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, Px(8));
    ImGui::Begin("##rr_fog_hint", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                     ImGuiWindowFlags_NoNav);
    {
        FontScope font(FontRole::UI, 16); // popped before End: ImGui wants the window's font stack balanced
        const Hotkey& hk = p.MutableConfig().acHotkey;
        if (hk.Valid())
            ImGui::Text(Tr("O vidro está embaçando por dentro: ligue o ar-condicionado (%s)", "The glass is fogging up inside: switch the air conditioning on (%s)"),
                        FormatHotkey(hk).c_str());
        else
            ImGui::TextUnformatted(Tr("O vidro está embaçando por dentro: ligue o ar-condicionado no painel (aba Clima)",
                                      "The glass is fogging up inside: switch the air conditioning on in the panel (Climate tab)"));
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
}

// The notice of water that stays away (Plugin::WaterNoticeAlpha): why, in a line, and how to report it - near the top of the
// screen while the panel is closed, a few times a session at most.
void DrawWaterNotice(Plugin& p) {
    const float a = p.WaterNoticeAlpha();
    const ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.20f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.82f);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, a);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, Px(18, 12));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, Px(8));
    ImGui::Begin("##rr_water_notice", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                     ImGuiWindowFlags_NoNav);
    // (sizes: at 17 and 14 the two lines were 11 pixels high on a 1080p picture, session e392 - a notice the player must not miss)
    {
        FontScope font(FontRole::UI, 25); // popped before End: ImGui wants the window's font stack balanced
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 226, 64, 255));
        ImGui::Text("RealisticRain - %s", WaterFaultText(p.WaterNoticeReason()));
        ImGui::PopStyleColor();
    }
    {
        FontScope font(FontRole::UI, 19);
        ImGui::Text(Tr("As gotas do próprio jogo continuam aparecendo. Para relatar: painel (%s), aba DIAGNÓSTICO, \"Gerar pacote de diagnóstico\".",
                       "The game's own raindrops keep showing. To report it: panel (%s), DIAGNOSTICS tab, \"Make a diagnostic pack\"."),
                    FormatHotkey(p.MutableConfig().menuHotkey).c_str());
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
}

// A test's label (Plugin::TestLabel, the harness's `label <text>`): which behaviour this step of an in-game test shows, large and
// centred at the top of the screen - the user follows the tests on the screen, not in a log.
void DrawTestLabel(Plugin& p) {
    const ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.045f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.86f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, Px(22, 12));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, Px(8));
    ImGui::Begin("##rr_test_label", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                     ImGuiWindowFlags_NoNav);
    {
        FontScope font(FontRole::UI, 30); // popped before End: ImGui wants the window's font stack balanced
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 226, 64, 255));
        ImGui::TextUnformatted(p.TestLabel().c_str());
        ImGui::PopStyleColor();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
}

// Debug overlay of the vectors that drive the water: in the windshield's plane (as seen from inside: x right, y up the
// glass) gravity, the truck's inertia, the airflow at the glass centre and the resultant - the velocity a 20 uL drop
// resting there settles to, from the simulation's own physics - plus the wiper blades; and a top view of the truck with
// its velocity, the wind and the relative air, with the angle the rain arrives at.
void DrawVectors(Plugin& p) {
    const RuntimeStats& s = p.Stats();
    if (s.glassWidth <= 0.0 || s.glassHeight <= 0.0) return;
    // Left, vertically centred: clear of the game's speedometer (bottom left) and route advisor (bottom right).
    ImGui::SetNextWindowPos(ImVec2(Px(10), ImGui::GetIO().DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.0f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##rr_vectors", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                     ImGuiWindowFlags_NoNav);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    auto arrow = [dl](ImVec2 o, ImVec2 v, ImU32 col) {
        const ImVec2 tip(o.x + v.x, o.y + v.y);
        dl->AddLine(o, tip, col, Px(2.0f));
        const float len = std::sqrt(v.x * v.x + v.y * v.y);
        if (len < Px(4.0f)) return;
        const ImVec2 d(v.x / len, v.y / len), n(-d.y, d.x);
        dl->AddTriangleFilled(tip, tip - d * Px(8) + n * Px(4), tip - d * Px(8) - n * Px(4), col);
    };
    const ImU32 cGravity = IM_COL32(90, 150, 255, 255), cInertia = IM_COL32(255, 160, 40, 255), cAir = IM_COL32(60, 230, 230, 255);
    const ImU32 cDrop = IM_COL32(255, 255, 255, 255), cWiper = IM_COL32(170, 170, 170, 255), cSpeed = IM_COL32(80, 230, 80, 255), cWind = IM_COL32(240, 220, 60, 255);

    // Windshield plane.
    ImGui::TextUnformatted(Tr("Para-brisa (visto de dentro)", "Windshield (seen from inside)"));
    const float boxW = Px(260.0f), scale = boxW / static_cast<float>(s.glassWidth), boxH = static_cast<float>(s.glassHeight) * scale;
    const ImVec2 c0 = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(boxW, boxH));
    dl->AddRect(c0, ImVec2(c0.x + boxW, c0.y + boxH), IM_COL32(200, 200, 200, 160));
    auto glassToScreen = [&](double x, double y) { return ImVec2(c0.x + static_cast<float>((x + 0.5 * s.glassWidth) * scale), c0.y + boxH - static_cast<float>(y * scale)); };
    for (int a = 0; a < s.wiperArms && a < 4; ++a) {
        const ImVec2 pv = glassToScreen(s.wiperPivotX[a], s.wiperPivotY[a]);
        const ImVec2 tip = glassToScreen(s.wiperPivotX[a] + s.wiperLength[a] * std::cos(s.wiperAngle[a]), s.wiperPivotY[a] + s.wiperLength[a] * std::sin(s.wiperAngle[a]));
        dl->AddLine(pv, tip, cWiper, Px(3.0f));
    }
    const ImVec2 mid = glassToScreen(0.0, 0.5 * s.glassHeight);
    const float accScale = Px(6.0f);    // px per m/s^2
    const float airScale = Px(2.5f);    // px per m/s
    const float dropScale = Px(300.0f); // px per m/s
    arrow(mid, ImVec2(static_cast<float>(s.gravityGlass.x) * accScale, -static_cast<float>(s.gravityGlass.y) * accScale), cGravity);
    arrow(mid, ImVec2(static_cast<float>(s.inertialGlass.x) * accScale, -static_cast<float>(s.inertialGlass.y) * accScale), cInertia);
    arrow(mid, ImVec2(static_cast<float>(s.airGlass.x) * airScale, -static_cast<float>(s.airGlass.y) * airScale), cAir);
    arrow(mid, ImVec2(static_cast<float>(s.dropVelocityGlass.x) * dropScale, -static_cast<float>(s.dropVelocityGlass.y) * dropScale), cDrop);
    ImGui::TextColored(ImColor(cGravity), Tr("gravidade %s", "gravity %s"), Num(std::hypot(s.gravityGlass.x, s.gravityGlass.y), 1));
    ImGui::SameLine();
    ImGui::TextColored(ImColor(cInertia), Tr("inércia %s m/s²", "inertia %s m/s²"), Num(std::hypot(s.inertialGlass.x, s.inertialGlass.y), 2));
    ImGui::TextColored(ImColor(cAir), Tr("ar %s m/s", "airflow %s m/s"), Num(std::hypot(s.airGlass.x, s.airGlass.y), 1));
    ImGui::SameLine();
    ImGui::TextColored(ImColor(cDrop), Tr("gota de 20 µL %s m/s", "20 µL drop %s m/s"), Num(std::hypot(s.dropVelocityGlass.x, s.dropVelocityGlass.y), 2));

    // Top view of the truck (forward up).
    ImGui::Separator();
    ImGui::TextUnformatted(Tr("Vista de cima (frente para cima)", "Top view (forward is up)"));
    const float topW = Px(260.0f), topH = Px(150.0f), topScale = Px(2.0f); // px per m/s
    const ImVec2 t0 = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(topW, topH));
    const ImVec2 tc(t0.x + topW * 0.5f, t0.y + topH * 0.5f);
    dl->AddRect(tc - Px(10, 22), tc + Px(10, 22), IM_COL32(200, 200, 200, 200));
    const Vec3& v = s.vehicleVelocity;
    const Vec3 windVehicle = s.relativeAir + s.vehicleVelocity; // relative air = wind - velocity (cabin ~ vehicle space)
    arrow(tc, ImVec2(static_cast<float>(v.x) * topScale, static_cast<float>(v.z) * topScale), cSpeed);
    arrow(tc, ImVec2(static_cast<float>(windVehicle.x) * topScale, static_cast<float>(windVehicle.z) * topScale), cWind);
    arrow(tc, ImVec2(static_cast<float>(s.relativeAir.x) * topScale, static_cast<float>(s.relativeAir.z) * topScale), cAir);
    const double horiz = std::hypot(s.rainRelative.x, s.rainRelative.z);
    ImGui::TextColored(ImColor(cSpeed), Tr("caminhão %s km/h", "truck %s km/h"), Num(Length(v) * 3.6, 0));
    ImGui::SameLine();
    ImGui::TextColored(ImColor(cWind), Tr("vento %s m/s", "wind %s m/s"), Num(std::hypot(windVehicle.x, windVehicle.z), 1));
    ImGui::SameLine();
    ImGui::TextColored(ImColor(cAir), "%s", Tr("ar relativo", "relative air"));
    ImGui::Text(Tr("A chuva chega a %s° da vertical", "Rain arrives at %s° from vertical"), Num(std::atan2(horiz, std::fabs(s.rainRelative.y)) * 180.0 / IM_PI, 0));
    ImGui::End();
}

} // namespace

int PanelPageCount() { return kPageCount; }

const char* PanelPageId(int page) {
    if (page >= 0 && page < kPageTabs) return kPages[page].id;
    return page == kPageTabs ? "compact" : nullptr;
}

void SetPanelPage(int page) {
    if (page >= 0 && page < kPageCount) g_requestedPage = page;
}

void SetGraphicsTab(int tab) {
    if (tab >= 0 && tab < kGfxTabCount) g_gfxTab = tab;
}

void SetChooserLang(Lang lang) {
    g_chooserInit = true;
    g_chooserLang = lang;
}

void ShowDevWindow(bool show) { g_devWindow = show && DevExtension() != nullptr; }
void PushPanelFont(float size) { ImGui::PushFont(FontOf(FontRole::UI), size * RoleScale(FontRole::UI)); }
void PopPanelFont() { ImGui::PopFont(); }

void DrawPanel(Plugin& p, bool panelOpen) {
    Config& c = p.MutableConfig();
    const bool chooser = c.language.empty();
    Lang lang = chooser ? ChooserLang() : LangFromSetting(c.language);
    if (!LanguageDrawable(lang)) lang = Lang::En; // a script no installed font draws (the setting itself stays)
    SetLang(lang);
    SelectFontLang(lang);
    if (c.debugMode && c.showVectors) DrawVectors(p);
    if (!panelOpen) {
        g_wasOpen = false;
        if (c.debugMode && c.showStats) DrawStatsHud(p);
        if (p.FogHintAlpha() > 0.0f) DrawFogHint(p);
        if (p.WaterNoticeAlpha() > 0.0f) DrawWaterNotice(p);
        if (!p.TestLabel().empty()) DrawTestLabel(p);
        return;
    }
    if (!g_wasOpen) {
        g_wasOpen = true;
        g_multiplayer = game::MultiplayerLoaded();
    }
    if (g_requestedPage >= 0) {
        if (g_requestedPage == kPageTabs) {
            g_compact = true;
        } else {
            g_compact = false;
            g_page = g_requestedPage;
        }
        g_requestedPage = -1;
    }
    // Esc closes, unless it is cancelling a text entry, a popup or a hotkey capture (checked before this frame's items).
    bool close = ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::IsAnyItemActive() && !p.CapturingHotkey() &&
                 !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    if (!chooser)
        for (int i = 0; i < kPageTabs; ++i)
            if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | static_cast<ImGuiKey>(ImGuiKey_1 + i))) {
                g_page = i;
                g_compact = false;
            }

    Edits e;
    Live L;
    ReadLive(p, L);
    g_gauge = g_gauge < 0.0f ? static_cast<float>(p.Stats().rainIntensity) : Approach(g_gauge, static_cast<float>(p.Stats().rainIntensity), 0.12f);
    const std::uint32_t defaultTabs = DefaultTabsMask(c);

    // Docked at the bottom centre; the header drags it for this session only.
    const ImGuiIO& io = ImGui::GetIO();
    if (std::fabs(Scale() - g_offsetScale) > 0.001f) {
        g_offset = ImVec2(0, 0);
        g_offsetScale = Scale();
    }
    const float w = Px(chooser ? kChooserW : kW), h = Px(chooser ? kChooserH : (g_compact ? kCompactH : PanelHeight()));
    ImVec2 pos((io.DisplaySize.x - w) * 0.5f + g_offset.x, io.DisplaySize.y - Px(12) - h + g_offset.y);
    pos.x = std::clamp(pos.x, Px(48) - w, io.DisplaySize.x - Px(48));
    pos.y = std::clamp(pos.y, 0.0f, io.DisplaySize.y - Px(48));
    pos = ImFloor(pos);
    ImGui::SetNextWindowPos(pos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    const bool visible = ImGui::Begin("###rr_panel", nullptr,
                                      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar();
    if (visible) {
        g_w0 = ImGui::GetWindowPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        if (chooser) {
            if (DrawLanguageChooser(p, e)) close = true;
        } else {
            // Drag area under the header (later items win the hover).
            ImGui::SetCursorScreenPos(g_w0);
            ImGui::SetNextItemAllowOverlap();
            ImGui::InvisibleButton("##rr.drag", ImVec2(w, Px(g_compact ? kCompactH : kHeadH)));
            if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) g_offset += io.MouseDelta;
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) g_offset = ImVec2(0, 0);

            // Light bar in the rain's colour.
            dl->AddRectFilled(At(24, 0), At(1256, 2), Cl(L.rain.chip == Chip::Off ? pal::kStrong : L.rain.color), Px(1));
            DrawBrand(dl, L, g_compact ? 26.0f : 22.0f);
            dl->AddLine(At(196, 12), At(196, g_compact ? 40.0f : 32.0f), Cl(pal::kDivider), Thin());

            if (g_compact) {
                if (DrawCompact(p, L)) close = true;
            } else {
                DrawTabs(p, e, defaultTabs);
                if (DrawHeaderRight(p, e)) close = true;
                dl->AddLine(At(0, kHeadH), At(kW, kHeadH), Cl(pal::kDivider), Thin());
                DrawRail(p, L, defaultTabs);

                ImGui::SetCursorScreenPos(At(kRailW, kHeadH));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, Px(16, 12));
                if (ImGui::BeginChild("##rr.page", Px(kW - kRailW, PanelHeight() - kHeadH), ImGuiChildFlags_AlwaysUseWindowPadding,
                                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
                    // A tab set aside for its defaults stays editable, dimmed: its values are kept but not applied.
                    const bool dim = g_page < kDefaultTabCount && ((defaultTabs >> g_page) & 1u);
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, Px(14, 10));
                    if (dim) ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.45f);
                    PageAt(g_page).draw(p, e, L);
                    if (dim) ImGui::PopStyleVar();
                    ImGui::PopStyleVar();
                }
                ImGui::EndChild();
                ImGui::PopStyleVar();
            }
        }
        ImGui::PopStyleVar();
    }
    ImGui::End();
    if (g_devWindow && !chooser) {
        const RRDevExtension* dev = DevExtension();
        if (dev && dev->drawWindow) dev->drawWindow(&g_devWindow);
        else g_devWindow = false;
    }
    if (e.save) {
        g_saveOk = p.SaveConfig();
        g_savedAt = ImGui::GetTime();
    }
    if (close) p.SetPanelOpen(false);
}

} // namespace rr::ui
