#include "../../src/backend_win/keybind.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static const AsbKeybind palette = ASB_KEYBIND_PALETTE_DEFAULT;

static void check_serialization(void)
{
    char text[ASB_KEYBIND_TEXT_CAPACITY];
    AsbKeybind binding;
    CHECK(asb_keybind_format(&palette, text, sizeof(text)));
    CHECK(!strcmp(text, "Ctrl+;+P"));
    CHECK(asb_keybind_format(&palette, text, sizeof("Ctrl+;+P")));
    CHECK(!asb_keybind_format(&palette, text, strlen("Ctrl+;+P")));
    CHECK(asb_keybind_parse(" ctrl + ; + p ", &binding));
    CHECK(asb_keybind_pack(&binding) == 0x0250ba01);
    CHECK(asb_keybind_unpack(0x0250ba01, &binding));
    CHECK(binding.mods == ASB_KEYBIND_CTRL && binding.count == 2);
    CHECK(binding.keys[0] == VK_OEM_1 && binding.keys[1] == 'P');

    CHECK(asb_keybind_parse("win+shift+alt+ctrl+F24+Numpad9", &binding));
    CHECK(binding.keys[0] == VK_F24 && binding.keys[1] == VK_NUMPAD9);
    CHECK(asb_keybind_format(&binding, text, sizeof(text)));
    CHECK(!strcmp(text, "Ctrl+Shift+Alt+Win+F24+Numpad9"));
    CHECK(asb_keybind_parse("Win+NumpadAdd+=", &binding));
    CHECK(binding.keys[0] == VK_ADD && binding.keys[1] == VK_OEM_PLUS);
    CHECK(asb_keybind_format(&binding, text, sizeof(text)));
    CHECK(!strcmp(text, "Win+NumpadAdd+="));

    CHECK(asb_keybind_parse("Alt+Home", &binding));
    binding.keys[1] = 'Q'; /* The unused key does not affect a single-key binding. */
    int packed = asb_keybind_pack(&binding);
    CHECK(packed == 0x01002404);
    CHECK(asb_keybind_unpack(packed, &binding));
    CHECK(binding.count == 1 && binding.keys[0] == VK_HOME && !binding.keys[1]);
    CHECK(!asb_keybind_unpack(packed | (1 << 16), &binding));
    CHECK(!asb_keybind_unpack(-1, &binding));
    CHECK(!asb_keybind_unpack(0, &binding));
    CHECK(asb_keybind_pack(&binding) == packed);

    /* Each valid key stays the same through canonical text and JSON. */
    for (unsigned vk = 0; vk <= 0xff; ++vk) {
        AsbKeybind original = { ASB_KEYBIND_WIN, { (BYTE)vk, 0 }, 1 };
        if (!asb_keybind_valid(&original)) continue;
        CHECK(asb_keybind_format(&original, text, sizeof(text)));
        CHECK(asb_keybind_parse(text, &binding));
        CHECK(asb_keybind_pack(&binding) == asb_keybind_pack(&original));
        CHECK(asb_keybind_unpack(asb_keybind_pack(&original), &binding));
        CHECK(binding.keys[0] == vk);
    }
}

static void check_invalid_bindings(void)
{
    const char *invalid[] = {
        "", "P", "Shift+P", "Ctrl", "Ctrl+Shift", "Ctrl+Alt+Del",
        "Ctrl+Shift+Alt+P+Delete", "Ctrl+P+P", "Ctrl+A+B+C", "Ctrl+P+Alt",
        "Ctrl+Ctrl+P", "+Ctrl+P", "Ctrl++P", "Ctrl+P+", "Ctrl+Unknown",
        "Ctrl+F0", "Ctrl+F25", "Ctrl+VK_FG", "Ctrl+VK_A3", "Ctrl+VK_01"
    };
    AsbKeybind binding = palette;
    for (size_t i = 0; i < ARRAYSIZE(invalid); ++i) CHECK(!asb_keybind_parse(invalid[i], &binding));
    CHECK(asb_keybind_pack(&binding) == asb_keybind_pack(&palette));

    const BYTE modifiers[] = { VK_SHIFT, VK_CONTROL, VK_MENU, VK_LWIN, VK_RWIN,
        VK_LSHIFT, VK_RSHIFT, VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU };
    for (size_t i = 0; i < ARRAYSIZE(modifiers); ++i) {
        binding.keys[1] = modifiers[i];
        CHECK(!asb_keybind_valid(&binding));
    }
    binding = palette;
    binding.mods |= 0x80;
    CHECK(!asb_keybind_valid(&binding) && !asb_keybind_pack(&binding));
    CHECK(asb_keybind_parse("Ctrl+Del", &binding));
    CHECK(asb_keybind_parse("Alt+Tab", &binding));
    CHECK(asb_keybind_parse("Win+Shift+S", &binding));
}

static void check_match_and_releases(void)
{
    AsbKeybindMatcher matcher = {0};
    BYTE ctrl = ASB_KEYBIND_CTRL;
    CHECK(asb_keybind_feed(&matcher, &palette, VK_CONTROL, FALSE, ctrl) == ASB_KEYBIND_PASS);
    CHECK(asb_keybind_feed(&matcher, &palette, VK_OEM_1, FALSE, ctrl) == ASB_KEYBIND_HOLD);
    CHECK(asb_keybind_feed(&matcher, &palette, VK_OEM_1, FALSE, ctrl) == ASB_KEYBIND_HOLD);
    CHECK(asb_keybind_feed(&matcher, &palette, 'P', FALSE, ctrl) == ASB_KEYBIND_MATCH);
    CHECK(asb_keybind_feed(&matcher, &palette, 'P', FALSE, ctrl) == ASB_KEYBIND_HOLD);
    CHECK(asb_keybind_feed(&matcher, &palette, VK_CONTROL, TRUE, 0) == ASB_KEYBIND_PASS);
    CHECK(asb_keybind_feed(&matcher, &palette, 'P', TRUE, 0) == ASB_KEYBIND_HOLD);
    CHECK(asb_keybind_feed(&matcher, NULL, VK_OEM_1, TRUE, 0) == ASB_KEYBIND_HOLD);
    CHECK(asb_keybind_feed(&matcher, &palette, 'P', FALSE, 0) == ASB_KEYBIND_PASS);
    CHECK(asb_keybind_feed(&matcher, &palette, 'P', TRUE, 0) == ASB_KEYBIND_PASS);
    CHECK(asb_keybind_feed(&matcher, &palette, VK_OEM_1, FALSE, ctrl) == ASB_KEYBIND_HOLD);
    CHECK(asb_keybind_feed(&matcher, &palette, 'P', FALSE, ctrl) == ASB_KEYBIND_MATCH);
    CHECK(asb_keybind_feed(&matcher, &palette, VK_OEM_1, TRUE, ctrl) == ASB_KEYBIND_HOLD);
    CHECK(asb_keybind_feed(&matcher, &palette, 'P', TRUE, ctrl) == ASB_KEYBIND_HOLD);
}

static void check_replay_and_order(void)
{
    AsbKeybindMatcher matcher = {0};
    BYTE ctrl = ASB_KEYBIND_CTRL;
    CHECK(asb_keybind_feed(&matcher, &palette, VK_OEM_1, FALSE, ctrl) == ASB_KEYBIND_HOLD);
    CHECK(asb_keybind_feed(&matcher, &palette, VK_OEM_1, TRUE, ctrl) == ASB_KEYBIND_REPLAY);
    CHECK(matcher.replay_vk == VK_OEM_1);

    CHECK(asb_keybind_feed(&matcher, &palette, VK_OEM_1, FALSE, ctrl) == ASB_KEYBIND_HOLD);
    CHECK(asb_keybind_feed(&matcher, &palette, 'X', FALSE, ctrl) == ASB_KEYBIND_REPLAY);
    CHECK(matcher.replay_vk == VK_OEM_1);
    CHECK(asb_keybind_feed(&matcher, &palette, VK_OEM_1, FALSE, ctrl) == ASB_KEYBIND_PASS);
    CHECK(asb_keybind_feed(&matcher, &palette, 'P', FALSE, ctrl) == ASB_KEYBIND_PASS);
    CHECK(asb_keybind_feed(&matcher, &palette, VK_OEM_1, TRUE, ctrl) == ASB_KEYBIND_PASS);

    /* P is already down. Its repeat cannot complete the combo. */
    CHECK(asb_keybind_feed(&matcher, &palette, VK_OEM_1, FALSE, ctrl) == ASB_KEYBIND_HOLD);
    CHECK(asb_keybind_feed(&matcher, &palette, 'P', FALSE, ctrl) == ASB_KEYBIND_REPLAY);
    CHECK(asb_keybind_feed(&matcher, &palette, 'P', TRUE, ctrl) == ASB_KEYBIND_PASS);
    CHECK(asb_keybind_feed(&matcher, &palette, VK_OEM_1, TRUE, ctrl) == ASB_KEYBIND_PASS);

    CHECK(asb_keybind_feed(&matcher, &palette, VK_OEM_1, FALSE, ctrl) == ASB_KEYBIND_HOLD);
    CHECK(asb_keybind_feed(&matcher, &palette, VK_CONTROL, TRUE, 0) == ASB_KEYBIND_REPLAY);
    CHECK(matcher.replay_vk == VK_OEM_1);
    CHECK(asb_keybind_feed(&matcher, &palette, VK_OEM_1, TRUE, 0) == ASB_KEYBIND_PASS);
    CHECK(asb_keybind_feed(&matcher, &palette, VK_OEM_1, FALSE,
        ctrl | ASB_KEYBIND_SHIFT) == ASB_KEYBIND_PASS);
}

static void check_single_key(void)
{
    AsbKeybindMatcher matcher = {0};
    const AsbKeybind single = { ASB_KEYBIND_WIN, { VK_F6, 0 }, 1 };
    CHECK(asb_keybind_feed(&matcher, &single, VK_F6, FALSE, 0) == ASB_KEYBIND_PASS);
    CHECK(asb_keybind_feed(&matcher, &single, VK_F6, FALSE, single.mods) == ASB_KEYBIND_PASS);
    CHECK(asb_keybind_feed(&matcher, &single, VK_F6, TRUE, single.mods) == ASB_KEYBIND_PASS);
    CHECK(asb_keybind_feed(&matcher, &single, VK_F6, FALSE, single.mods) == ASB_KEYBIND_MATCH);
    CHECK(asb_keybind_feed(&matcher, &single, VK_F6, FALSE, single.mods) == ASB_KEYBIND_HOLD);
    CHECK(asb_keybind_feed(&matcher, &single, VK_F6, TRUE, 0) == ASB_KEYBIND_HOLD);
}

int main(void)
{
    check_serialization();
    check_invalid_bindings();
    check_match_and_releases();
    check_replay_and_order();
    check_single_key();
    puts("Keybind tests passed.");
    return 0;
}
