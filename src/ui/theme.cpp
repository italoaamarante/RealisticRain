#include "ui/theme.h"

#include "ui/fredoka.h"

#include <windows.h>

#include <algorithm>
#include <cfloat>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>

#include "utils/log.h"

namespace rr::ui {
namespace {

// Two sets of the four roles: the Han characters of Chinese and of Japanese share code points but not shapes, so the set
// used for Japanese lists the Japanese font before the Chinese one and every other language the reverse. Identical (the
// same fonts) when the machine has one CJK font or none.
FontSet g_sets[2];
const FontSet* g_fonts = &g_sets[0];
bool g_drawable[kLangCount];
// Chinese and Japanese characters need more pixels than Latin capitals to stay legible: the Display role (the small upper-case
// labels, 11-12 px) grows by this for those two languages.
float g_cjkDisplayScale = 1.0f;

// A system font file read once into ImGui-allocated memory (the atlas frees what it owns with IM_FREE).
struct FontFile {
    void* data = nullptr;
    int size = 0;
    bool handedOff = false; // the atlas owns `data` (passed once with FontDataOwnedByAtlas = true)
};

FontFile ReadSystemFont(const wchar_t* name) {
    FontFile f;
    wchar_t dir[MAX_PATH];
    const UINT n = GetWindowsDirectoryW(dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return f;
    std::wstring path = std::wstring(dir) + L"\\Fonts\\" + name;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return f;
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 100 && sz.QuadPart < (64ll << 20)) {
        void* buf = IM_ALLOC(static_cast<size_t>(sz.QuadPart));
        DWORD read = 0;
        if (buf && ReadFile(h, buf, static_cast<DWORD>(sz.QuadPart), &read, nullptr) && read == static_cast<DWORD>(sz.QuadPart)) {
            f.data = buf;
            f.size = static_cast<int>(sz.QuadPart);
        } else if (buf) {
            IM_FREE(buf);
        }
    }
    CloseHandle(h);
    return f;
}

std::wstring FontPath(const wchar_t* name) {
    wchar_t dir[MAX_PATH];
    const UINT n = GetWindowsDirectoryW(dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    return std::wstring(dir) + L"\\Fonts\\" + name;
}

// A system font file mapped read-only (the CJK fonts weigh 10-20 MB: the pages the glyphs touch are all that is ever read).
// Never unmapped: the atlas of any overlay may borrow the view for the life of the process. handedOff = the atlas does not own it.
FontFile MapSystemFont(const wchar_t* name) {
    static std::map<std::wstring, FontFile> cache;
    const std::wstring path = FontPath(name);
    if (path.empty()) return {};
    if (const auto it = cache.find(path); it != cache.end()) return it->second;
    FontFile f;
    f.handedOff = true;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz{};
        if (GetFileSizeEx(h, &sz) && sz.QuadPart > 100 && sz.QuadPart < (256ll << 20)) {
            if (HANDLE m = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
                f.data = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
                if (f.data) f.size = static_cast<int>(sz.QuadPart);
                CloseHandle(m); // the view keeps the mapping alive
            }
        }
        CloseHandle(h);
    }
    cache.emplace(path, f);
    return f;
}

// --- Glyph coverage (sfnt cmap, formats 4 and 12) ---------------------------------------------------------------------------
std::uint32_t Be16(const std::uint8_t* p) { return (static_cast<std::uint32_t>(p[0]) << 8) | p[1]; }
std::uint32_t Be32(const std::uint8_t* p) { return (Be16(p) << 16) | Be16(p + 2); }

// True when the font (face 0 of a collection) has a glyph for `cp`.
bool FontHasGlyph(const FontFile& f, std::uint32_t cp) {
    const auto* d = static_cast<const std::uint8_t*>(f.data);
    const std::size_t n = static_cast<std::size_t>(f.size);
    auto in = [&](std::size_t off, std::size_t len) { return off + len <= n; };
    if (!d || !in(0, 16)) return false;
    std::size_t sfnt = 0;
    if (!std::memcmp(d, "ttcf", 4)) {
        if (!in(12, 4)) return false;
        sfnt = Be32(d + 12);
    }
    if (!in(sfnt, 12)) return false;
    const std::uint32_t tables = Be16(d + sfnt + 4);
    std::size_t cmap = 0;
    for (std::uint32_t i = 0; i < tables; ++i) {
        const std::size_t rec = sfnt + 12 + 16u * i;
        if (!in(rec, 16)) return false;
        if (!std::memcmp(d + rec, "cmap", 4)) cmap = Be32(d + rec + 8);
    }
    if (!cmap || !in(cmap, 4)) return false;
    const std::uint32_t subtables = Be16(d + cmap + 2);
    for (std::uint32_t i = 0; i < subtables; ++i) {
        const std::size_t rec = cmap + 4 + 8u * i;
        if (!in(rec, 8)) return false;
        const std::size_t sub = cmap + Be32(d + rec + 4);
        if (!in(sub, 8)) continue;
        const std::uint32_t format = Be16(d + sub);
        if (format == 4 && cp <= 0xFFFF) {
            const std::uint32_t segX2 = Be16(d + sub + 6);
            const std::size_t end = sub + 14, start = end + segX2 + 2, delta = start + segX2, range = delta + segX2;
            if (!in(end, 4u * segX2 + 2)) continue;
            for (std::uint32_t s = 0; s < segX2; s += 2) {
                if (Be16(d + end + s) < cp) continue;
                if (Be16(d + start + s) > cp) break;
                const std::uint32_t ro = Be16(d + range + s);
                std::uint32_t g;
                if (ro == 0) {
                    g = (cp + Be16(d + delta + s)) & 0xFFFF;
                } else {
                    const std::size_t at = range + s + ro + 2u * (cp - Be16(d + start + s));
                    if (!in(at, 2)) break;
                    g = Be16(d + at);
                    if (g) g = (g + Be16(d + delta + s)) & 0xFFFF;
                }
                if (g) return true;
                break;
            }
        } else if (format == 12 && in(sub, 16)) {
            const std::uint32_t groups = Be32(d + sub + 12);
            for (std::uint32_t g = 0; g < groups; ++g) {
                const std::size_t at = sub + 16 + 12u * g;
                if (!in(at, 12)) break;
                if (cp >= Be32(d + at) && cp <= Be32(d + at + 4)) return true;
            }
        }
    }
    return false;
}

bool FontHasAll(const FontFile& f, const std::uint32_t* cps, std::size_t count) {
    if (!f.data) return false;
    for (std::size_t i = 0; i < count; ++i)
        if (!FontHasGlyph(f, cps[i])) return false;
    return true;
}
template <std::size_t N> bool FontHasAll(const FontFile& f, const std::uint32_t (&cps)[N]) { return FontHasAll(f, cps, N); }

// The first of `names` (system font files) that has every code point of `probe`, mapped; empty when none has.
template <std::size_t N, std::size_t M>
FontFile FirstCovering(const wchar_t* const (&names)[N], const std::uint32_t (&probe)[M], std::wstring* chosen) {
    for (const wchar_t* name : names) {
        FontFile f = MapSystemFont(name);
        if (FontHasAll(f, probe)) {
            if (chosen) *chosen = name;
            return f;
        }
    }
    return {};
}

// Adds one source of `file` to the atlas. The first successful use hands the buffer to the atlas; later ones borrow it.
ImFont* AddSource(ImFontAtlas* atlas, FontFile& file, float sizePixels, bool merge, const ImWchar* exclude = nullptr, float fixedAdvance = 0.0f) {
    if (!file.data) return nullptr;
    ImFontConfig cfg;
    cfg.FontDataOwnedByAtlas = !file.handedOff;
    cfg.MergeMode = merge;
    cfg.SizePixels = sizePixels;
    cfg.GlyphExcludeRanges = exclude;
    if (fixedAdvance > 0.0f) cfg.GlyphMinAdvanceX = cfg.GlyphMaxAdvanceX = fixedAdvance;
    cfg.Flags |= ImFontFlags_NoLoadError;
    ImFont* font = atlas->AddFontFromMemoryTTF(file.data, file.size, sizePixels, &cfg);
    if (font) {
        file.handedOff = true;
    } else if (cfg.FontDataOwnedByAtlas) {
        file.data = nullptr; // a failed owned add frees the buffer (ImFontAtlas::AddFont rollback)
        file.size = 0;
    }
    return font;
}

void FreeUnused(FontFile& f) {
    if (f.data && !f.handedOff) IM_FREE(f.data);
    f.data = nullptr;
}

// Candidate system fonts, best first (read from the Windows Fonts folder; nothing is shipped).
constexpr const wchar_t* kZhFonts[] = {L"msyh.ttc", L"Deng.ttf", L"simhei.ttf", L"simsun.ttc"};
constexpr const wchar_t* kJaFonts[] = {L"YuGothM.ttc", L"YuGothR.ttc", L"meiryo.ttc", L"msgothic.ttc"};
constexpr const wchar_t* kKoFonts[] = {L"malgun.ttf", L"gulim.ttc", L"batang.ttc"}; // Windows' Hangul fonts (Malgun Gothic first)
// Code points a font must have to draw the language's texts and its own name in the list.
constexpr std::uint32_t kProbeRu[] = {0x0416, 0x0436, 0x044F, 0x0401, 0x042B};
constexpr std::uint32_t kProbePl[] = {0x0105, 0x0107, 0x0119, 0x0142, 0x0144, 0x00F3, 0x015B, 0x017A, 0x017C};
constexpr std::uint32_t kProbeDe[] = {0x00E4, 0x00F6, 0x00FC, 0x00DF, 0x00C4, 0x00D6, 0x00DC};
constexpr std::uint32_t kProbeTr[] = {0x011E, 0x011F, 0x0130, 0x0131, 0x015E, 0x015F, 0x00F6, 0x00FC, 0x00E7, 0x00D6, 0x00DC, 0x00C7};
constexpr std::uint32_t kProbeEs[] = {0x00F1, 0x00BF, 0x00A1, 0x00E9, 0x00FA};
constexpr std::uint32_t kProbeIt[] = {0x00E0, 0x00E8, 0x00E9, 0x00EC, 0x00F2, 0x00F9, 0x00C8};
constexpr std::uint32_t kProbeZh[] = {0x7B80, 0x4F53, 0x4E2D, 0x6587, 0x96E8, 0x522E, 0x73BB, 0x7483};
constexpr std::uint32_t kProbeJa[] = {0x65E5, 0x672C, 0x8A9E, 0x3042, 0x30A2, 0x30FC, 0x96E8, 0x7A93};
constexpr std::uint32_t kProbeKo[] = {0xD55C, 0xAD6D, 0xC5B4, 0xBE44, 0xC55E, 0xC720, 0xB9AC, 0xAC00, 0xD798};

// One set of the four roles. `cjk` are the fonts merged behind the Latin ones, in order (those with a file only).
FontSet BuildSet(ImFontAtlas* atlas, FontFile& segoe, FontFile& semibold, FontFile& bahn, FontFile* const (&cjk)[3]) {
    FontSet set;
    auto addCjk = [&](float size) {
        for (FontFile* f : cjk)
            if (f->data) AddSource(atlas, *f, size, true);
    };
    // BINO QAP: the channel's font (Fredoka, built in) for the texts and titles; Segoe UI fills what it lacks.
    auto fredoka = [&](const unsigned char* data, int size) {
        ImFontConfig cfg;
        cfg.FontDataOwnedByAtlas = false;
        cfg.SizePixels = 16.0f;
        ImFont* font = atlas->AddFontFromMemoryTTF(const_cast<unsigned char*>(data), size, 16.0f, &cfg);
        if (font) AddSource(atlas, segoe, 16.0f, true);
        return font;
    };
    set.ui = fredoka(kFredoka400, static_cast<int>(sizeof(kFredoka400)));
    if (!set.ui) set.ui = AddSource(atlas, segoe, 16.0f, false);
    if (!set.ui) {
        ImFontConfig cfg;
        cfg.SizePixels = 16.0f;
        set.ui = atlas->AddFontDefaultVector(&cfg);
    }
    addCjk(16.0f);
    set.uiSemibold = fredoka(kFredoka700, static_cast<int>(sizeof(kFredoka700)));
    if (!set.uiSemibold) set.uiSemibold = AddSource(atlas, semibold, 16.0f, false);
    if (set.uiSemibold)
        addCjk(16.0f);
    else
        set.uiSemibold = set.ui;

    set.display = fredoka(kFredoka400, static_cast<int>(sizeof(kFredoka400))); // (BINO QAP: no bold, only the brand)
    if (set.display) addCjk(16.0f);

    // Num: Bahnschrift's digits at a fixed advance (its figures are proportional), then the rest of Bahnschrift, then
    // Segoe UI. 0.57 em = the widest digit ("4"), so the digits never overlap.
    if (set.display) {
        static const ImWchar kOnlyDigits[] = {0x0001, 0x002F, 0x003A, 0xFFFF, 0};
        set.num = AddSource(atlas, bahn, 15.0f, false, kOnlyDigits, 0.57f * 15.0f);
        if (set.num) {
            AddSource(atlas, bahn, 15.0f, true);
            AddSource(atlas, segoe, 15.0f, true);
            addCjk(15.0f);
        }
    }
    if (!set.display || !set.num) {
        set.display = set.num = set.ui;
        set.displayScale = 1.35f;
    }
    return set;
}

} // namespace

void LoadFonts() {
    ImGuiIO& io = ImGui::GetIO();
    ImFontAtlas* atlas = io.Fonts;
    g_sets[0] = g_sets[1] = FontSet{};
    g_fonts = &g_sets[0];

    FontFile segoe = ReadSystemFont(L"segoeui.ttf");
    FontFile semibold = ReadSystemFont(L"seguisb.ttf");
    FontFile bahn = ReadSystemFont(L"bahnschrift.ttf");

    // Which languages the installed fonts can draw. Latin, Latin Extended-A and Cyrillic come from Segoe UI; Chinese and Japanese
    // from the first CJK system font that has the characters (a Japanese font may stand in for Chinese's missing glyphs and the
    // other way round, so the second one is merged too).
    std::wstring zhName, jaName;
    FontFile zh = FirstCovering(kZhFonts, kProbeZh, &zhName);
    FontFile ja = FirstCovering(kJaFonts, kProbeJa, &jaName);
    std::wstring koName;
    FontFile ko = FirstCovering(kKoFonts, kProbeKo, &koName); // Hangul: neither the Chinese nor the Japanese fonts have it, so it is merged last
    if (!ja.data && FontHasAll(zh, kProbeJa)) { // a Chinese font with kana: better than no Japanese
        ja = zh;
        jaName = zhName;
    }
    const bool haveSegoe = segoe.data != nullptr && FontHasAll(segoe, kProbeRu);
    for (bool& d : g_drawable) d = true;
    g_drawable[static_cast<int>(Lang::Ru)] = haveSegoe;
    g_drawable[static_cast<int>(Lang::Pl)] = segoe.data != nullptr && FontHasAll(segoe, kProbePl);
    g_drawable[static_cast<int>(Lang::Es)] = segoe.data == nullptr || FontHasAll(segoe, kProbeEs);
    g_drawable[static_cast<int>(Lang::De)] = segoe.data == nullptr || FontHasAll(segoe, kProbeDe);
    g_drawable[static_cast<int>(Lang::Tr)] = segoe.data == nullptr || FontHasAll(segoe, kProbeTr);
    g_drawable[static_cast<int>(Lang::It)] = segoe.data == nullptr || FontHasAll(segoe, kProbeIt);
    g_drawable[static_cast<int>(Lang::Zh)] = zh.data != nullptr;
    g_drawable[static_cast<int>(Lang::Ja)] = ja.data != nullptr;
    g_drawable[static_cast<int>(Lang::Ko)] = ko.data != nullptr;
    static bool s_logged = false;
    if (!s_logged) { // once per session, whatever the number of overlays
        s_logged = true;
        for (Lang l : {Lang::Ru, Lang::Zh, Lang::Ja, Lang::Es, Lang::Pl, Lang::De, Lang::Tr, Lang::Ko})
            if (!g_drawable[static_cast<int>(l)]) LogWarn("Panel language {}: no installed font draws it; it is not offered", LangSetting(l));
        LogInfo("Panel CJK fonts: Chinese {}, Japanese {}, Korean {}", zh.data ? "yes" : "none", ja.data ? "yes" : "none", ko.data ? "yes" : "none");
    }

    FontFile* zhFirst[3] = {&zh, &ja, &ko};
    const bool separate = zh.data && ja.data && zh.data != ja.data;
    g_sets[0] = BuildSet(atlas, segoe, semibold, bahn, zhFirst);
    if (separate) {
        FontFile* jaFirst[3] = {&ja, &zh, &ko};
        g_sets[1] = BuildSet(atlas, segoe, semibold, bahn, jaFirst);
    } else {
        g_sets[1] = g_sets[0];
    }
    const bool segoeUi = g_sets[0].ui != nullptr && segoe.data != nullptr;
    FreeUnused(segoe);
    FreeUnused(semibold);
    FreeUnused(bahn);
    io.FontDefault = g_sets[0].ui;
    LogInfo("Panel fonts: UI {}, semibold {}, display/numbers {}", segoeUi ? "Segoe UI" : "ImGui default (segoeui.ttf missing)",
            g_sets[0].uiSemibold != g_sets[0].ui ? "Segoe UI Semibold" : "= UI", g_sets[0].displayScale == 1.0f ? "Bahnschrift" : "= UI (x1.35)");
}

bool LanguageDrawable(Lang lang) { return g_drawable[static_cast<int>(lang)]; }

void SelectFontLang(Lang lang) {
    g_fonts = lang == Lang::Ja ? &g_sets[1] : &g_sets[0];
    g_cjkDisplayScale = lang == Lang::Ja || lang == Lang::Zh || lang == Lang::Ko ? 1.12f : 1.0f;
    if (ImGui::GetCurrentContext()) ImGui::GetIO().FontDefault = g_fonts->ui;
}

FontLangScope::FontLangScope(Lang lang) : prev_(g_fonts) { g_fonts = lang == Lang::Ja ? &g_sets[1] : &g_sets[0]; }
FontLangScope::~FontLangScope() { g_fonts = static_cast<const FontSet*>(prev_); }

const FontSet& Fonts() { return *g_fonts; }

ImFont* FontOf(FontRole role) {
    switch (role) {
    case FontRole::UI: return g_fonts->ui;
    case FontRole::UISemibold: return g_fonts->uiSemibold;
    case FontRole::Display: return g_fonts->display;
    case FontRole::Num: return g_fonts->num;
    }
    return g_fonts->ui;
}

float RoleScale(FontRole role) {
    return (role == FontRole::Display || role == FontRole::Num) ? g_fonts->displayScale * (role == FontRole::Display ? g_cjkDisplayScale : 1.0f) : 1.0f;
}

ImGuiStyle BaseStyle() {
    ImGuiStyle s;
    ImGui::StyleColorsDark(&s);
    s.WindowPadding = ImVec2(14, 10);
    s.FramePadding = ImVec2(10, 5);
    s.ItemSpacing = ImVec2(8, 8);
    s.ItemInnerSpacing = ImVec2(6, 4);
    s.WindowRounding = 30;
    s.ChildRounding = 14;
    s.FrameRounding = 12;
    s.PopupRounding = 12;
    s.GrabRounding = 8;
    s.ScrollbarRounding = 3;
    s.ScrollbarSize = 6;
    s.GrabMinSize = 16;
    s.WindowBorderSize = 1;
    s.ChildBorderSize = 1;
    s.PopupBorderSize = 1;
    s.FrameBorderSize = 0;
    s.DisabledAlpha = 0.38f;
    s.CircleTessellationMaxError = 0.25f;
    s.FontSizeBase = 16.0f;
    s.FontScaleMain = 1.0f;
    s.FontScaleDpi = 1.0f;
    s.HoverDelayShort = 0.15f;
    s.HoverDelayNormal = 0.35f;
    s.HoverStationaryDelay = 0.15f;
    s.HoverFlagsForTooltipMouse = ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_Stationary | ImGuiHoveredFlags_AllowWhenDisabled;

    auto v4 = [](ImU32 c, float a = 1.0f) {
        ImVec4 v = ImGui::ColorConvertU32ToFloat4(c);
        v.w *= a;
        return v;
    };
    ImVec4* c = s.Colors;
    const ImVec4 clear(0, 0, 0, 0);
    c[ImGuiCol_Text] = v4(pal::kText);
    c[ImGuiCol_TextDisabled] = v4(pal::kText3);
    c[ImGuiCol_WindowBg] = v4(pal::kWindow, 0.96f);
    c[ImGuiCol_ChildBg] = v4(pal::kCard);
    c[ImGuiCol_PopupBg] = v4(pal::kPopup, 0.98f);
    // Cards are drawn by hand; every ImGui border (main window, popups, tooltips) is the window line.
    c[ImGuiCol_Border] = v4(pal::kLineWindow);
    c[ImGuiCol_BorderShadow] = clear;
    c[ImGuiCol_FrameBg] = v4(pal::kControl);
    c[ImGuiCol_FrameBgHovered] = v4(pal::kHover);
    c[ImGuiCol_FrameBgActive] = v4(pal::kActive);
    c[ImGuiCol_Button] = v4(pal::kControl);
    c[ImGuiCol_ButtonHovered] = v4(pal::kHover);
    c[ImGuiCol_ButtonActive] = v4(pal::kActive);
    c[ImGuiCol_Header] = v4(pal::kHover);
    c[ImGuiCol_HeaderHovered] = v4(pal::kActive);
    c[ImGuiCol_HeaderActive] = v4(pal::kTrack);
    c[ImGuiCol_ScrollbarBg] = clear;
    c[ImGuiCol_ScrollbarGrab] = v4(pal::kTrack);
    c[ImGuiCol_ScrollbarGrabHovered] = v4(pal::kScrollHover);
    c[ImGuiCol_ScrollbarGrabActive] = v4(pal::kText2);
    c[ImGuiCol_CheckMark] = v4(pal::kFill);
    c[ImGuiCol_SliderGrab] = v4(pal::kFill);
    c[ImGuiCol_SliderGrabActive] = v4(pal::kFill);
    c[ImGuiCol_Separator] = v4(pal::kDivider);
    c[ImGuiCol_SeparatorHovered] = v4(pal::kDivider);
    c[ImGuiCol_SeparatorActive] = v4(pal::kDivider);
    c[ImGuiCol_TextSelectedBg] = v4(pal::kWhite, 0.25f); // not cyan: cyan means AUTO
    c[ImGuiCol_InputTextCursor] = v4(pal::kText);
    c[ImGuiCol_NavCursor] = v4(pal::kWhite, 0.60f);
    for (ImGuiCol i : {ImGuiCol_TitleBg, ImGuiCol_TitleBgActive, ImGuiCol_TitleBgCollapsed, ImGuiCol_MenuBarBg, ImGuiCol_Tab, ImGuiCol_TabHovered,
                       ImGuiCol_TabSelected, ImGuiCol_TabSelectedOverline, ImGuiCol_TabDimmed, ImGuiCol_TabDimmedSelected,
                       ImGuiCol_TabDimmedSelectedOverline, ImGuiCol_ResizeGrip, ImGuiCol_ResizeGripHovered, ImGuiCol_ResizeGripActive})
        c[i] = clear;
    return s;
}

float ComputePanelScale(float dpiMultiplier, float width, float height) {
    if (width <= 0.0f || height <= 0.0f) return 1.0f;
    const float s0 = (dpiMultiplier > 0.0f ? dpiMultiplier : 1.0f) * std::clamp(height / 1080.0f, 1.0f, 2.5f);
    const float s = std::min({s0, (width - 32.0f) / 1280.0f, (height * 0.5f) / 356.0f});
    return std::max(s, 0.25f);
}

} // namespace rr::ui
