#pragma once
// The keys the player's game has on the keyboard, read from the profile's controls.sii (BINO QAP): the washer works the
// wipers with the game's own wiper key, and the panel warns when a hotkey of the plugin is one the game already uses.
#include <filesystem>
#include <string>

namespace rr::game {

struct GameKeys {
    bool read = false;       // a controls.sii was read
    unsigned wiperVk = 0;    // the first plain keyboard key on the wipers (0: none)
    std::string text;        // the file's text
};

// The virtual-key code of a controls.sii key name ("p", "f5", "space"; 0: one the plugin does not press).
unsigned VkOfKeyName(const std::string& name);
GameKeys ParseGameKeys(const std::string& controls);
// The first action of the game bound to this key alone ("" : none).
std::string GameActionOnKey(const GameKeys& keys, unsigned vk);
// The most recently written controls.sii under documents/profiles and documents/steam_profiles.
GameKeys ReadGameKeys(const std::filesystem::path& documents);

} // namespace rr::game
