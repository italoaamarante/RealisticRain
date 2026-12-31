#include "game/game_keys.h"
#include "test_framework.h"

using namespace rr::game;

RR_TEST(GameKeys_WiperKeyAndKeysAlreadyUsed) {
    const char* wheelOnly = " config_lines[0]: \"mix wipers `joy.b5?0 | semantical.wipers?0`\"\n"
                            " config_lines[1]: \"mix radioup `keyboard.a?0`\"\n";
    const GameKeys a = ParseGameKeys(wheelOnly);
    RR_CHECK(a.read && a.wiperVk == 0u);
    RR_CHECK(GameActionOnKey(a, 'A') == "radioup" && GameActionOnKey(a, 'J').empty());
    const GameKeys b = ParseGameKeys(" config_lines[0]: \"mix wipers `keyboard.lctrl?0 & keyboard.o?0 | keyboard.p?0 | joy.b5?0`\"\n");
    RR_CHECK(b.wiperVk == static_cast<unsigned>('P'));
    RR_CHECK(VkOfKeyName("f5") == 0x74u && VkOfKeyName("num3") == 0x63u && VkOfKeyName("lshift") == 0u);
    RR_CHECK(!ParseGameKeys("").read);
}
