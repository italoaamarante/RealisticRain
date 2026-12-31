#include "game/game_keys.h"

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <sstream>
#include <system_error>

namespace rr::game {

unsigned VkOfKeyName(const std::string& n) {
    if (n.size() == 1 && std::isalnum(static_cast<unsigned char>(n[0]))) return static_cast<unsigned>(std::toupper(static_cast<unsigned char>(n[0])));
    if (n.size() >= 2 && n.size() <= 3 && n[0] == 'f' && std::isdigit(static_cast<unsigned char>(n[1]))) {
        const int k = std::atoi(n.c_str() + 1);
        return k >= 1 && k <= 12 ? 0x70u + static_cast<unsigned>(k - 1) : 0u;
    }
    if (n.size() == 4 && n.rfind("num", 0) == 0 && std::isdigit(static_cast<unsigned char>(n[3]))) return 0x60u + static_cast<unsigned>(n[3] - '0');
    if (n == "space") return 0x20u;
    return 0u;
}

namespace {

// Calls f(action, key name) for every keyboard key that works alone in a "mix <action> `...`" line.
template <class F> void EachKey(const std::string& text, F f) {
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const size_t mix = line.find("\"mix ");
        if (mix == std::string::npos) continue;
        const size_t name = mix + 5, open = line.find('`', name), close = line.rfind('`');
        if (open == std::string::npos || close <= open) continue;
        std::string action = line.substr(name, open - name);
        while (!action.empty() && action.back() == ' ') action.pop_back();
        const std::string expr = line.substr(open + 1, close - open - 1);
        // (alternatives are split by '|'; one with '&' or '!' is a combination, not a key of its own)
        std::istringstream alts(expr);
        std::string alt;
        while (std::getline(alts, alt, '|')) {
            if (alt.find('&') != std::string::npos || alt.find('!') != std::string::npos) continue;
            const size_t k = alt.find("keyboard.");
            if (k == std::string::npos) continue;
            size_t end = k + 9;
            while (end < alt.size() && std::isalnum(static_cast<unsigned char>(alt[end]))) ++end;
            f(action, alt.substr(k + 9, end - k - 9));
        }
    }
}

} // namespace

GameKeys ParseGameKeys(const std::string& controls) {
    GameKeys keys;
    keys.text = controls;
    keys.read = controls.find("\"mix ") != std::string::npos;
    EachKey(controls, [&](const std::string& action, const std::string& key) {
        if (action == "wipers" && keys.wiperVk == 0) keys.wiperVk = VkOfKeyName(key);
    });
    return keys;
}

std::string GameActionOnKey(const GameKeys& keys, unsigned vk) {
    std::string found;
    EachKey(keys.text, [&](const std::string& action, const std::string& key) {
        if (found.empty() && VkOfKeyName(key) == vk && action != "wipers") found = action;
    });
    return found;
}

GameKeys ReadGameKeys(const std::filesystem::path& documents) {
    std::filesystem::path newest;
    std::filesystem::file_time_type when{};
    std::error_code ec;
    for (const char* folder : {"profiles", "steam_profiles"}) {
        for (std::filesystem::directory_iterator it(documents / folder, ec), end; !ec && it != end; it.increment(ec)) {
            const std::filesystem::path file = it->path() / "controls.sii";
            std::error_code e;
            const auto t = std::filesystem::last_write_time(file, e);
            if (!e && (newest.empty() || t > when)) newest = file, when = t;
        }
        ec.clear();
    }
    if (newest.empty()) return {};
    std::ifstream in(newest, std::ios::binary);
    if (!in) return {};
    return ParseGameKeys(std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()));
}

} // namespace rr::game
